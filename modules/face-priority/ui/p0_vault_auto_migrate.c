/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 — Track 5: Z8FaceVault Auto-Migration Engine (V3 -> V4 / V5)
 *
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - 0 writable .data/.bss globals
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 LL/SC, 0 heap, 0 libc dependencies
 *   - Strict const read-only vault access (SHA-256 bit-for-bit invariant)
 */
#include "p0_vault_auto_migrate.h"
#include "z8_ai_ui_abi.h"

#if defined(__aarch64__) && defined(__ELF__) && \
    !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && \
    !defined(Z8_ENROLL_HOST_TEST) && !defined(Z8_CONC_HOST_TEST) && !defined(TRACK5_HOST_TEST)
#define P0_MIG_SEC(nm) __attribute__((section(".face_vault.migrate." #nm)))
#else
#define P0_MIG_SEC(nm)
#endif

/* ============================================================================
 * 1. Pure Freestanding Utilities (0 Libc, 0 FP, 0 Globals)
 * ============================================================================ */

static P0_MIG_SEC(mig_zero) void mig_zero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static P0_MIG_SEC(mig_copy) void mig_copy(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static inline void mig_cpu_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#else
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
#endif
}

/* Tableless IEEE 802.3 CRC32 (0 B .rodata, 0 LL/SC, bit-exact with z8_face_vault_crc32) */
P0_MIG_SEC(p0_vault_crc32) uint32_t p0_vault_crc32(const uint8_t *buf, uint32_t len) {
    if (!buf) return 0u;
    uint32_t crc = UINT32_C(0xFFFFFFFF);
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1u) ^ (UINT32_C(0xEDB88320) & mask);
        }
    }
    return ~crc;
}

/* ============================================================================
 * 2. 156x156 Enrollment Thumbnail Vault Helpers & Read-Only Views
 * ============================================================================ */

P0_MIG_SEC(p0_vault156_init) void p0_vault156_init(P0FaceVault156 *v) {
    if (!v) return;
    mig_zero(v, sizeof(*v));
    v->hdr.magic       = P0_VAULT156_MAGIC;
    v->hdr.version     = P0_VAULT156_VERSION;
    v->hdr.thumb_w     = P0_VAULT156_W;
    v->hdr.thumb_h     = P0_VAULT156_H;
    v->hdr.pixel_fmt   = P0_VAULT_PXFMT_RGB565;
    v->hdr.total_bytes = (uint32_t)sizeof(P0FaceVault156);
    p0_vault156_seal_crc(v);
}

P0_MIG_SEC(p0_vault156_seal_crc) void p0_vault156_seal_crc(P0FaceVault156 *v) {
    if (!v) return;
    v->hdr.magic       = P0_VAULT156_MAGIC;
    v->hdr.version     = P0_VAULT156_VERSION;
    v->hdr.thumb_w     = P0_VAULT156_W;
    v->hdr.thumb_h     = P0_VAULT156_H;
    v->hdr.pixel_fmt   = P0_VAULT_PXFMT_RGB565;
    v->hdr.total_bytes = (uint32_t)sizeof(P0FaceVault156);
    v->hdr.crc32       = p0_vault_crc32((const uint8_t *)v->entries,
                                        (uint32_t)sizeof(v->entries));
}

P0_MIG_SEC(p0_vault156_verify_crc) int p0_vault156_verify_crc(const P0FaceVault156 *v) {
    if (!v) return 0;
    if (v->hdr.magic != P0_VAULT156_MAGIC ||
        v->hdr.version != P0_VAULT156_VERSION ||
        v->hdr.thumb_w != P0_VAULT156_W ||
        v->hdr.thumb_h != P0_VAULT156_H ||
        v->hdr.pixel_fmt != P0_VAULT_PXFMT_RGB565 ||
        v->hdr.total_bytes != (uint32_t)sizeof(P0FaceVault156)) {
        return 0;
    }
    uint32_t calc = p0_vault_crc32((const uint8_t *)v->entries,
                                   (uint32_t)sizeof(v->entries));
    return (calc == v->hdr.crc32) ? 1 : 0;
}

P0_MIG_SEC(p0_vault156_record_sample) int p0_vault156_record_sample(
    P0FaceVault156         *v,
    uint32_t                person_slot,
    uint32_t                sample_slot,
    const Z8FaceSampleMeta *meta_in,
    const uint16_t          rgb565[P0_VAULT156_PIXELS]
) {
    if (!v || !meta_in || !rgb565) return 0;
    if (person_slot >= Z8_FACE_VAULT_PERSONS || sample_slot >= Z8_FACE_VAULT_SLOTS) return 0;
    if (v->hdr.magic != P0_VAULT156_MAGIC) {
        p0_vault156_init(v);
    }
    P0FaceVault156Entry *e = &v->entries[person_slot][sample_slot];
    Z8FaceSampleMeta m;
    mig_copy(&m, meta_in, sizeof(m));
    m.valid = 1u;
    if (m.sharpness > 999u) m.sharpness = 999u;
    if (m.yaw_deg < -60) m.yaw_deg = -60;
    if (m.yaw_deg >  60) m.yaw_deg =  60;
    v->hdr.capture_seq++;
    m.capture_seq = v->hdr.capture_seq;
    mig_copy(&e->meta, &m, sizeof(m));
    mig_copy(e->rgb565, rgb565, sizeof(e->rgb565));
    v->hdr.seq++;
    p0_vault156_seal_crc(v);
    return 1;
}

P0_MIG_SEC(p0_vault_view_from_v64) void p0_vault_view_from_v64(
    const Z8FaceVault   *v64,
    P0VaultReadOnlyView *out
) {
    if (!out) return;
    out->kind = (uint32_t)P0_VAULT_SRC_64;
    out->v64  = v64;
    out->v156 = (const P0FaceVault156 *)0;
}

P0_MIG_SEC(p0_vault_view_from_v156) void p0_vault_view_from_v156(
    const P0FaceVault156 *v156,
    P0VaultReadOnlyView  *out
) {
    if (!out) return;
    out->kind = (uint32_t)P0_VAULT_SRC_156;
    out->v64  = (const Z8FaceVault *)0;
    out->v156 = v156;
}

/* ============================================================================
 * 3. Internal Slot Validation & Gallery Manipulation Helpers
 * ============================================================================ */

static P0_MIG_SEC(mig_validate_vault_hdr) int mig_validate_vault_hdr(
    const P0VaultReadOnlyView *vr,
    int                       *out_crc_ok
) {
    if (out_crc_ok) *out_crc_ok = 0;
    if (!vr) return 0;
    if (vr->kind == (uint32_t)P0_VAULT_SRC_156) {
        const P0FaceVault156 *v = vr->v156;
        if (!v) return 0;
        if (v->hdr.magic != P0_VAULT156_MAGIC ||
            v->hdr.version != P0_VAULT156_VERSION ||
            v->hdr.thumb_w != P0_VAULT156_W ||
            v->hdr.thumb_h != P0_VAULT156_H ||
            v->hdr.pixel_fmt != P0_VAULT_PXFMT_RGB565 ||
            v->hdr.total_bytes != (uint32_t)sizeof(P0FaceVault156)) {
            return 0;
        }
        uint32_t calc = p0_vault_crc32((const uint8_t *)v->entries, (uint32_t)sizeof(v->entries));
        if (out_crc_ok) *out_crc_ok = (calc == v->hdr.crc32) ? 1 : 0;
        return 1;
    }
    if (vr->kind == (uint32_t)P0_VAULT_SRC_64) {
        const Z8FaceVault *v = vr->v64;
        if (!v) return 0;
        if (v->hdr.magic != Z8_FACE_VAULT_MAGIC ||
            v->hdr.version != Z8_FACE_VAULT_VERSION ||
            v->hdr.total_bytes != (uint32_t)sizeof(Z8FaceVault)) {
            return 0;
        }
        uint32_t calc = p0_vault_crc32((const uint8_t *)v->entries, (uint32_t)sizeof(v->entries));
        if (out_crc_ok) *out_crc_ok = (calc == v->hdr.crc32) ? 1 : 0;
        return 1;
    }
    return 0;
}

/* Fetch strictly const thumbnail pointer & metadata; returns 1 if non-empty & non-corrupt */
static P0_MIG_SEC(mig_get_valid_thumb) int mig_get_valid_thumb(
    const P0VaultReadOnlyView *vr,
    uint32_t                   person_idx,
    uint32_t                   sample_slot,
    const Z8FaceSampleMeta   **out_meta,
    const uint16_t           **out_px,
    uint32_t                  *out_w,
    uint32_t                  *out_h
) {
    if (out_meta) *out_meta = (const Z8FaceSampleMeta *)0;
    if (out_px)   *out_px   = (const uint16_t *)0;
    if (out_w)    *out_w    = 0u;
    if (out_h)    *out_h    = 0u;
    if (!vr || person_idx >= Z8_FACE_VAULT_PERSONS || sample_slot >= Z8_FACE_VAULT_SLOTS) {
        return 0;
    }

    const Z8FaceSampleMeta *m  = (const Z8FaceSampleMeta *)0;
    const uint16_t         *px = (const uint16_t *)0;
    uint32_t w = 0u, h = 0u;

    if (vr->kind == (uint32_t)P0_VAULT_SRC_156 && vr->v156) {
        m  = &vr->v156->entries[person_idx][sample_slot].meta;
        px = vr->v156->entries[person_idx][sample_slot].rgb565;
        w  = P0_VAULT156_W;
        h  = P0_VAULT156_H;
    } else if (vr->kind == (uint32_t)P0_VAULT_SRC_64 && vr->v64) {
        m  = &vr->v64->entries[person_idx][sample_slot].meta;
        px = vr->v64->entries[person_idx][sample_slot].rgb565;
        w  = Z8_FACE_THUMB_W;
        h  = Z8_FACE_THUMB_H;
    } else {
        return 0;
    }

    if (!m || !px || m->valid != 1u || m->source > Z8_FSRC_AUTO_LEARN) {
        return 0;
    }

    /* Fast integer corruption / flat-frame check across 64 strided pixels:
     * rejects all-zero, all-0xFFFF, or constant-fill corrupted thumbnail buffers. */
    uint32_t total = w * h;
    uint32_t stride = total / 64u;
    if (stride == 0u) stride = 1u;
    uint16_t min_v = 0xFFFFu;
    uint16_t max_v = 0x0000u;
    for (uint32_t i = 0u; i < total; i += stride) {
        uint16_t v = px[i];
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
    }
    if (min_v == max_v) {
        return 0; /* Flat/zeroed/saturated corrupt thumbnail */
    }

    if (out_meta) *out_meta = m;
    if (out_px)   *out_px   = px;
    if (out_w)    *out_w    = w;
    if (out_h)    *out_h    = h;
    return 1;
}

static P0_MIG_SEC(mig_embed_norm2_ok) int mig_embed_norm2_ok(
    const int8_t *emb,
    uint32_t      dim
) {
    if (!emb || (dim != 64u && dim != 128u)) return 0;
    uint32_t norm2 = 0u;
    for (uint32_t d = 0u; d < dim; ++d) {
        int32_t v = (int32_t)emb[d];
        norm2 += (uint32_t)(v * v);
    }
    return (norm2 >= P0_MIG_NORM2_MIN && norm2 <= P0_MIG_NORM2_MAX) ? 1 : 0;
}

/* Strip non-A1A templates from person entry (preserving A1A templates 0x80 intact!) */
static P0_MIG_SEC(mig_strip_facenp_keep_a1a) void mig_strip_facenp_keep_a1a(
    z8_face_person_v2_t *per,
    uint32_t             target_dim
) {
    uint32_t tcnt = (per->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)per->template_count : Z8_FACE_V2_MAX_TEMPLATES;
    uint32_t dst = 0u;
    for (uint32_t t = 0u; t < tcnt; ++t) {
        uint8_t btag = (uint8_t)(per->pose_tags[t] & 0xC0u);
        if (btag != Z8_FACE_TAG_BACKEND_A1A) {
            continue; /* Drop old V3 FACENP (0x40) and untagged legacy (0x00) */
        }
        if (dst != t) {
            per->pose_tags[dst] = per->pose_tags[t];
            mig_copy(per->templates[dst], per->templates[t], Z8_FACE_V2_EMBED_MAX_DIM);
        }
        dst++;
    }
    for (uint32_t t = dst; t < Z8_FACE_V2_MAX_TEMPLATES; ++t) {
        per->pose_tags[t] = 0u;
        mig_zero(per->templates[t], Z8_FACE_V2_EMBED_MAX_DIM);
    }
    per->template_count = (uint8_t)dst;
    per->embed_dim      = (uint8_t)target_dim;
}

static P0_MIG_SEC(mig_person_append_tag) int mig_person_append_tag(
    z8_face_person_v2_t *per,
    uint32_t             dim,
    const int8_t        *emb,
    uint8_t              tag
) {
    uint32_t tcnt = (per->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)per->template_count : Z8_FACE_V2_MAX_TEMPLATES;
    int target = -1;
    for (uint32_t t = 0u; t < tcnt; ++t) {
        if ((per->pose_tags[t] & 0xC3u) == (tag & 0xC3u)) {
            target = (int)t;
            break;
        }
    }
    if (target < 0) {
        if (tcnt >= Z8_FACE_V2_MAX_TEMPLATES) return 0;
        target = (int)tcnt;
        per->template_count = (uint8_t)(tcnt + 1u);
    }
    per->pose_tags[(uint32_t)target] = tag;
    mig_zero(per->templates[(uint32_t)target], Z8_FACE_V2_EMBED_MAX_DIM);
    mig_copy(per->templates[(uint32_t)target], emb, dim);
    return 1;
}

static P0_MIG_SEC(mig_is_adapt_active) int mig_is_adapt_active(
    const Z8FaceGalleryV2 *gal,
    uint32_t               p
) {
    if (!gal || p >= Z8_FACE_V2_ADAPT_OFFSET) return 0;
    const z8_face_person_v2_t *ap = &gal->persons[p + Z8_FACE_V2_ADAPT_OFFSET];
    return (ap->enabled == 0u &&
            ap->priority_rank == (uint8_t)(Z8_FACE_V2_ADAPT_RANK_FLAG | p) &&
            ap->template_count > 0u) ? 1 : 0;
}

/* ============================================================================
 * 4. Public Migration API
 * ============================================================================ */

P0_MIG_SEC(p0_vault_auto_migrate_needed) int p0_vault_auto_migrate_needed(
    const Z8FaceGalleryV2 *gal,
    uint32_t               target_facenp_fp,
    uint32_t               target_a1a_fp,
    uint32_t               target_land5_fp,
    uint32_t               target_embed_dim
) {
    if (!gal || target_facenp_fp == 0u || !z8_face_gallery_v2_verify_crc(gal)) {
        return 0;
    }
    if (gal->person_count == 0u) return 0;
    if (gal->model_fingerprint != target_facenp_fp) return 1;
    if (target_embed_dim != 0u && gal->embed_dim != target_embed_dim) return 1;

    uint32_t np = (gal->person_count <= Z8_FACE_VAULT_PERSONS)
                ? gal->person_count : Z8_FACE_VAULT_PERSONS;
    for (uint32_t p = 0u; p < np; ++p) {
        if (!gal->persons[p].enabled) continue;
        z8_face_bundle_audit_t ba;
        z8_face_gallery_v2_audit_bundle(gal, p, target_facenp_fp, target_a1a_fp, target_land5_fp, &ba);
        if (!ba.fn_match || (ba.status_flags & (Z8_FACE_BAUDIT_FN_MISMATCH | Z8_FACE_BAUDIT_LEGACY_UNBOUND)) != 0u) {
            return 1;
        }
    }
    return 0;
}

P0_MIG_SEC(p0_vault_auto_migrate_run) int p0_vault_auto_migrate_run(
    const Z8FaceGalleryV2      *src_gal,
    const P0VaultReadOnlyView *vault_ro,
    const P0VaultMigrateCfg   *cfg,
    p0_vault_extract_fn_t      extract_fn,
    void                      *extract_ctx,
    Z8FaceGalleryV2           *dst_staging_gal,
    P0VaultMigrateReport      *out_report
) {
    P0VaultMigrateReport rep;
    mig_zero(&rep, sizeof(rep));
    rep.status = (int32_t)P0_MIG_ERR_ARGS;

    if (!src_gal || !vault_ro || !cfg || !extract_fn || !dst_staging_gal ||
        cfg->target_facenp_fp == 0u ||
        (cfg->target_embed_dim != 64u && cfg->target_embed_dim != 128u)) {
        if (out_report) mig_copy(out_report, &rep, sizeof(rep));
        return (int)P0_MIG_ERR_ARGS;
    }

    rep.prev_facenp_fp = src_gal->model_fingerprint;
    rep.new_facenp_fp  = cfg->target_facenp_fp;

    if (!z8_face_gallery_v2_verify_crc(src_gal)) {
        rep.status = (int32_t)P0_MIG_ERR_BAD_GALLERY;
        if (out_report) mig_copy(out_report, &rep, sizeof(rep));
        return (int)P0_MIG_ERR_BAD_GALLERY;
    }

    int vault_crc_ok = 0;
    if (!mig_validate_vault_hdr(vault_ro, &vault_crc_ok)) {
        rep.status = (int32_t)P0_MIG_ERR_BAD_VAULT;
        if (out_report) mig_copy(out_report, &rep, sizeof(rep));
        return (int)P0_MIG_ERR_BAD_VAULT;
    }
    rep.vault_crc_valid = (uint32_t)(vault_crc_ok ? 1u : 0u);
    if (!vault_crc_ok && !cfg->allow_partial_on_vault_crc) {
        rep.status = (int32_t)P0_MIG_ERR_VAULT_CRC;
        if (out_report) mig_copy(out_report, &rep, sizeof(rep));
        return (int)P0_MIG_ERR_VAULT_CRC;
    }

    /* Count pre-migration 0x9 / FN mismatches across enabled VIPs */
    uint32_t np = (src_gal->person_count <= Z8_FACE_VAULT_PERSONS)
                ? src_gal->person_count : Z8_FACE_VAULT_PERSONS;
    rep.vips_total = np;
    for (uint32_t p = 0u; p < np; ++p) {
        if (!src_gal->persons[p].enabled) continue;
        rep.vips_enabled++;
        z8_face_bundle_audit_t ba;
        z8_face_gallery_v2_audit_bundle(
            src_gal, p, cfg->target_facenp_fp, cfg->target_a1a_fp, cfg->target_land5_fp, &ba
        );
        if (!ba.fn_match || (ba.status_flags & Z8_FACE_BAUDIT_FN_MISMATCH) != 0u) {
            rep.pre_audit_0x9_count++;
        }
    }

    /* Copy source gallery into staging buffer (never touches src_gal in-place!) */
    if (dst_staging_gal != src_gal) {
        mig_copy(dst_staging_gal, src_gal, sizeof(Z8FaceGalleryV2));
    }

    if (!cfg->force_remigrate &&
        !p0_vault_auto_migrate_needed(src_gal, cfg->target_facenp_fp,
                                      cfg->target_a1a_fp, cfg->target_land5_fp,
                                      cfg->target_embed_dim)) {
        rep.post_crc_valid = (uint32_t)z8_face_gallery_v2_verify_crc(dst_staging_gal);
        rep.status = (int32_t)P0_MIG_ALREADY_CURRENT;
        if (out_report) mig_copy(out_report, &rep, sizeof(rep));
        return (int)P0_MIG_ALREADY_CURRENT;
    }

    /* Reset old FACENP per-person trust bitmask in staging so only newly migrated VIPs are stamped */
    dst_staging_gal->embed_dim         = cfg->target_embed_dim;
    dst_staging_gal->model_fingerprint = 0u;
    dst_staging_gal->reserved[0]       = 0u;
    dst_staging_gal->reserved[1]       = 0u;

    int any_slot_fault = 0;
    int8_t emb_buf[Z8_FACE_V2_EMBED_MAX_DIM];

    for (uint32_t p = 0u; p < np; ++p) {
        z8_face_person_v2_t *per = &dst_staging_gal->persons[p];
        if (!per->enabled) {
            rep.vip_flags[p] = P0_MIG_VIP_DISABLED;
            continue;
        }

        /* Collect which manual pose slots 0..3 existed in source gallery for this VIP */
        uint32_t src_core_mask = 0u;
        uint32_t old_tcnt = (per->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                          ? (uint32_t)per->template_count : Z8_FACE_V2_MAX_TEMPLATES;
        for (uint32_t t = 0u; t < old_tcnt; ++t) {
            uint8_t btag = (uint8_t)(per->pose_tags[t] & 0xC0u);
            if (btag == Z8_FACE_TAG_BACKEND_FACENP || btag == 0u) {
                src_core_mask |= (1u << (per->pose_tags[t] & 3u));
            }
        }

        /* Strip stale V3 FACENP / legacy vectors while keeping all A1A vectors intact */
        mig_strip_facenp_keep_a1a(per, cfg->target_embed_dim);

        uint32_t vip_core_ok = 0u;
        uint8_t  vflags      = 0u;

        /* Step A: Re-extract manual core templates (slots 0..3) from read-only vault */
        for (uint32_t s = 0u; s < Z8_FACE_VAULT_CORE_SLOTS; ++s) {
            const Z8FaceSampleMeta *meta = (const Z8FaceSampleMeta *)0;
            const uint16_t         *px   = (const uint16_t *)0;
            uint32_t tw = 0u, th = 0u;
            int thumb_ok = mig_get_valid_thumb(vault_ro, p, s, &meta, &px, &tw, &th);
            int had_in_gal = ((src_core_mask & (1u << s)) != 0u) ? 1 : 0;

            if (!had_in_gal && !thumb_ok) {
                continue; /* Empty unused pose slot */
            }

            rep.core_slots_attempted++;
            if (!thumb_ok) {
                rep.core_slots_corrupt++;
                vflags |= P0_MIG_VIP_SLOT_FAULT;
                any_slot_fault = 1;
                continue;
            }

            mig_zero(emb_buf, sizeof(emb_buf));
            int erc = extract_fn(extract_ctx, px, tw, th, meta, p, s,
                                 cfg->target_facenp_fp, cfg->target_embed_dim, emb_buf);
            if (erc != 0 || !mig_embed_norm2_ok(emb_buf, cfg->target_embed_dim)) {
                rep.core_slots_infer_failed++;
                vflags |= P0_MIG_VIP_SLOT_FAULT;
                any_slot_fault = 1;
                continue;
            }

            uint8_t ptag = (uint8_t)(Z8_FACE_TAG_BACKEND_FACENP | (s & 3u));
            if (s == 0u) ptag |= Z8_FACE_TAG_FRONTAL_BIT;
            if (mig_person_append_tag(per, cfg->target_embed_dim, emb_buf, ptag)) {
                rep.core_slots_migrated++;
                vip_core_ok++;
            } else {
                rep.core_slots_infer_failed++;
                vflags |= P0_MIG_VIP_SLOT_FAULT;
                any_slot_fault = 1;
            }
        }

        /* Step B: Re-extract auto-learned shadow adaptive templates (slots 4..7 -> persons[p+8]).
         * Always strip stale V3 FACENP shadow vectors; only populate new V4/V5 shadow vectors
         * if at least 1 manual core anchor succeeded (no orphaned shadow bank without anchor!). */
        if (cfg->migrate_shadow_slots && p < Z8_FACE_V2_ADAPT_OFFSET) {
            int had_shadow_bank = mig_is_adapt_active(dst_staging_gal, p);
            uint32_t src_shadow_mask = 0u;
            z8_face_person_v2_t *ap = &dst_staging_gal->persons[p + Z8_FACE_V2_ADAPT_OFFSET];
            if (had_shadow_bank) {
                uint32_t acnt = (ap->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                              ? (uint32_t)ap->template_count : Z8_FACE_V2_MAX_TEMPLATES;
                for (uint32_t t = 0u; t < acnt; ++t) {
                    if ((ap->pose_tags[t] & 0xC0u) == Z8_FACE_TAG_BACKEND_FACENP) {
                        src_shadow_mask |= (1u << (ap->pose_tags[t] & 3u));
                    }
                }
                mig_strip_facenp_keep_a1a(ap, cfg->target_embed_dim);
            }

            uint32_t shadow_ok = 0u;
            if (vip_core_ok > 0u) for (uint32_t r = 0u; r < Z8_FACE_VAULT_ADAPT_SLOTS; ++r) {
                uint32_t s = Z8_FACE_VAULT_CORE_SLOTS + r; /* Vault slot 4..7 */
                const Z8FaceSampleMeta *meta = (const Z8FaceSampleMeta *)0;
                const uint16_t         *px   = (const uint16_t *)0;
                uint32_t tw = 0u, th = 0u;
                int thumb_ok = mig_get_valid_thumb(vault_ro, p, s, &meta, &px, &tw, &th);
                int had_ring = ((src_shadow_mask & (1u << r)) != 0u) ? 1 : 0;

                if (!had_ring && !thumb_ok) {
                    continue;
                }

                rep.shadow_slots_attempted++;
                if (!thumb_ok) {
                    rep.shadow_slots_corrupt++;
                    vflags |= P0_MIG_VIP_SLOT_FAULT;
                    any_slot_fault = 1;
                    continue;
                }

                mig_zero(emb_buf, sizeof(emb_buf));
                int erc = extract_fn(extract_ctx, px, tw, th, meta, p, s,
                                     cfg->target_facenp_fp, cfg->target_embed_dim, emb_buf);
                if (erc != 0 || !mig_embed_norm2_ok(emb_buf, cfg->target_embed_dim)) {
                    rep.shadow_slots_infer_failed++;
                    vflags |= P0_MIG_VIP_SLOT_FAULT;
                    any_slot_fault = 1;
                    continue;
                }

                /* Initialize shadow bank header if vault had shadow sample on fresh bank */
                if (ap->priority_rank != (uint8_t)(Z8_FACE_V2_ADAPT_RANK_FLAG | p)) {
                    mig_zero(ap, sizeof(*ap));
                    ap->enabled       = 0u;
                    ap->priority_rank = (uint8_t)(Z8_FACE_V2_ADAPT_RANK_FLAG | p);
                    ap->embed_dim     = (uint8_t)cfg->target_embed_dim;
                    ap->label[0] = '@'; ap->label[1] = 'A'; ap->label[2] = 'D';
                    ap->label[3] = 'A'; ap->label[4] = 'P'; ap->label[5] = 'T';
                    ap->label[6] = '\0';
                }

                uint8_t stag = (uint8_t)(Z8_FACE_TAG_BACKEND_FACENP | 0x20u | (r & 3u));
                if (mig_person_append_tag(ap, cfg->target_embed_dim, emb_buf, stag)) {
                    rep.shadow_slots_migrated++;
                    shadow_ok++;
                } else {
                    rep.shadow_slots_infer_failed++;
                    vflags |= P0_MIG_VIP_SLOT_FAULT;
                    any_slot_fault = 1;
                }
            }
            if (shadow_ok > 0u) {
                vflags |= P0_MIG_VIP_HAS_SHADOW;
            }
        }

        /* Step C: Stamp composite model bundle for migrated VIPs (eliminates 0x9!) */
        if (vip_core_ok > 0u) {
            vflags |= P0_MIG_VIP_OK;
            rep.vips_migrated++;
            z8_face_gallery_v2_stamp_bundle(
                dst_staging_gal, p,
                cfg->target_facenp_fp, cfg->target_a1a_fp, cfg->target_land5_fp
            );
        } else {
            vflags |= P0_MIG_VIP_NO_CORE;
            rep.vips_failed++;
        }
        rep.vip_flags[p] = vflags;
    }

    /* Seal IEEE CRC32 over migrated persons[] */
    z8_face_gallery_v2_seal_crc(dst_staging_gal);
    rep.post_crc_valid = (uint32_t)z8_face_gallery_v2_verify_crc(dst_staging_gal);

    /* Post-migration audit: verify 0x9 elimination across enabled VIPs */
    for (uint32_t p = 0u; p < np; ++p) {
        if (!dst_staging_gal->persons[p].enabled) continue;
        z8_face_bundle_audit_t ba;
        z8_face_gallery_v2_audit_bundle(
            dst_staging_gal, p,
            cfg->target_facenp_fp, cfg->target_a1a_fp, cfg->target_land5_fp, &ba
        );
        if (ba.fn_match) {
            rep.post_fn_valid_mask |= (1u << p);
        } else {
            rep.post_audit_0x9_count++;
        }
    }

    if (rep.vips_enabled > 0u && rep.vips_migrated == 0u) {
        rep.status = (int32_t)P0_MIG_ERR_NO_VIP_MIGRATED;
    } else if (rep.vips_failed > 0u || any_slot_fault || !vault_crc_ok) {
        rep.status = (int32_t)P0_MIG_PARTIAL;
    } else {
        rep.status = (int32_t)P0_MIG_OK;
    }

    if (out_report) mig_copy(out_report, &rep, sizeof(rep));
    return (int)rep.status;
}

P0_MIG_SEC(p0_vault_auto_migrate_from_vault156) int p0_vault_auto_migrate_from_vault156(
    const Z8FaceGalleryV2   *src_gal,
    const P0FaceVault156    *vault156_ro,
    const P0VaultMigrateCfg *cfg,
    p0_vault_extract_fn_t    extract_fn,
    void                    *extract_ctx,
    Z8FaceGalleryV2         *dst_staging_gal,
    P0VaultMigrateReport    *out_report
) {
    P0VaultReadOnlyView vr;
    p0_vault_view_from_v156(vault156_ro, &vr);
    return p0_vault_auto_migrate_run(
        src_gal, &vr, cfg, extract_fn, extract_ctx, dst_staging_gal, out_report
    );
}

P0_MIG_SEC(p0_vault_auto_migrate_from_vault64) int p0_vault_auto_migrate_from_vault64(
    const Z8FaceGalleryV2   *src_gal,
    const Z8FaceVault       *vault64_ro,
    const P0VaultMigrateCfg *cfg,
    p0_vault_extract_fn_t    extract_fn,
    void                    *extract_ctx,
    Z8FaceGalleryV2         *dst_staging_gal,
    P0VaultMigrateReport    *out_report
) {
    P0VaultReadOnlyView vr;
    p0_vault_view_from_v64(vault64_ro, &vr);
    return p0_vault_auto_migrate_run(
        src_gal, &vr, cfg, extract_fn, extract_ctx, dst_staging_gal, out_report
    );
}

/* ============================================================================
 * 5. Lock-Free Multi-Reader / Single-Writer Atomic Gallery Store (0 LL/SC!)
 * ============================================================================ */

P0_MIG_SEC(p0_gal_store_init) int p0_gal_store_init(
    P0GalleryAtomicStore  *store,
    Z8FaceGalleryV2       *slot_pool,
    uint32_t               slot_count,
    const Z8FaceGalleryV2 *initial_gal
) {
    if (!store || !slot_pool || slot_count < 2u || !initial_gal) return 0;
    if (!z8_face_gallery_v2_verify_crc(initial_gal)) return 0;

    mig_zero(store, sizeof(*store));
    store->slots      = slot_pool;
    store->slot_count = slot_count;
    mig_copy(&slot_pool[0], initial_gal, sizeof(Z8FaceGalleryV2));
    for (uint32_t s = 1u; s < slot_count; ++s) {
        mig_zero(&slot_pool[s], sizeof(Z8FaceGalleryV2));
    }
    for (uint32_t r = 0u; r < P0_GAL_STORE_MAX_READERS; ++r) {
        __atomic_store_n(&store->reader_pin[r], P0_GAL_PIN_NONE, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&store->writer_busy, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&store->publish_seq, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&store->active_idx,  0u, __ATOMIC_RELEASE);
    return 1;
}

P0_MIG_SEC(p0_gal_store_reader_acquire) const Z8FaceGalleryV2 *p0_gal_store_reader_acquire(
    P0GalleryAtomicStore *store,
    uint32_t              reader_id
) {
    if (!store || !store->slots || store->slot_count < 2u || reader_id >= P0_GAL_STORE_MAX_READERS) {
        return (const Z8FaceGalleryV2 *)0;
    }
    for (;;) {
        uint32_t idx = __atomic_load_n(&store->active_idx, __ATOMIC_ACQUIRE);
        if (idx >= store->slot_count) return (const Z8FaceGalleryV2 *)0;
        /* Publish hazard pin with SEQ_CST so writer's scan cannot miss us */
        __atomic_store_n(&store->reader_pin[reader_id], idx, __ATOMIC_SEQ_CST);
        uint32_t idx2 = __atomic_load_n(&store->active_idx, __ATOMIC_SEQ_CST);
        if (idx2 == idx) {
            return &store->slots[idx];
        }
    }
}

P0_MIG_SEC(p0_gal_store_reader_release) void p0_gal_store_reader_release(
    P0GalleryAtomicStore *store,
    uint32_t              reader_id
) {
    if (!store || reader_id >= P0_GAL_STORE_MAX_READERS) return;
    /* Release store synchronizes-with writer's acquire load before slot reuse */
    __atomic_store_n(&store->reader_pin[reader_id], P0_GAL_PIN_NONE, __ATOMIC_RELEASE);
}

P0_MIG_SEC(p0_gal_store_publish_seq) uint32_t p0_gal_store_publish_seq(
    const P0GalleryAtomicStore *store
) {
    if (!store) return 0u;
    return __atomic_load_n(&store->publish_seq, __ATOMIC_ACQUIRE);
}

static P0_MIG_SEC(mig_store_pick_free_slot) uint32_t mig_store_pick_free_slot(
    P0GalleryAtomicStore *store,
    uint32_t              cur_active
) {
    uint32_t n = store->slot_count;
    for (;;) {
        for (uint32_t off = 1u; off < n; ++off) {
            uint32_t cand = (cur_active + off) % n;
            int pinned = 0;
            for (uint32_t r = 0u; r < P0_GAL_STORE_MAX_READERS; ++r) {
                uint32_t p = __atomic_load_n(&store->reader_pin[r], __ATOMIC_SEQ_CST);
                if (p == cand) {
                    pinned = 1;
                    break;
                }
            }
            if (!pinned) {
                /* Acquire fence pairs with each reader's release on reader_pin[r] */
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                return cand;
            }
        }
        mig_cpu_relax();
    }
}

P0_MIG_SEC(p0_vault_auto_migrate_store) int p0_vault_auto_migrate_store(
    P0GalleryAtomicStore      *store,
    const P0VaultReadOnlyView *vault_ro,
    const P0VaultMigrateCfg   *cfg,
    p0_vault_extract_fn_t      extract_fn,
    void                      *extract_ctx,
    P0VaultMigrateReport      *out_report
) {
    if (!store || !store->slots || store->slot_count < 2u) {
        if (out_report) {
            mig_zero(out_report, sizeof(*out_report));
            out_report->status = (int32_t)P0_MIG_ERR_ARGS;
        }
        return (int)P0_MIG_ERR_ARGS;
    }

    /* Single-writer invariant (no LL/SC): caller serializes writers; guard double-entry cleanly */
    if (__atomic_load_n(&store->writer_busy, __ATOMIC_ACQUIRE) != 0u) {
        if (out_report) {
            mig_zero(out_report, sizeof(*out_report));
            out_report->status = (int32_t)P0_MIG_ERR_ARGS;
        }
        return (int)P0_MIG_ERR_ARGS;
    }
    __atomic_store_n(&store->writer_busy, 1u, __ATOMIC_RELEASE);

    uint32_t cur_active = __atomic_load_n(&store->active_idx, __ATOMIC_ACQUIRE);
    uint32_t free_slot  = mig_store_pick_free_slot(store, cur_active);

    int rc = p0_vault_auto_migrate_run(
        &store->slots[cur_active],
        vault_ro,
        cfg,
        extract_fn,
        extract_ctx,
        &store->slots[free_slot],
        out_report
    );

    /* Only publish if migration produced a valid CRC-sealed gallery (OK or PARTIAL) */
    if (rc == (int)P0_MIG_OK || rc == (int)P0_MIG_PARTIAL) {
        uint32_t seq = __atomic_load_n(&store->publish_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&store->active_idx,  free_slot, __ATOMIC_SEQ_CST);
        __atomic_store_n(&store->publish_seq, seq + 1u,  __ATOMIC_RELEASE);
    }

    __atomic_store_n(&store->writer_busy, 0u, __ATOMIC_RELEASE);
    return rc;
}
