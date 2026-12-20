/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71r2 — Track C P0 Face Registration & Management UX Prototype
 * Deliverable 3: Unified 3-Entry Flow + Avatar Confirmation + Auto-Detect
 * Existing Person -> Supplement Prompt
 *
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - 0 writable .data/.bss globals.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 LL/SC.
 */
#include "p0_enroll_plan.h"
#include "p0_ui_labels.h"
#include <string.h>

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && !defined(P0_UX_HOST_TEST)
#pragma clang section text=".face_ux_p0" rodata=".face_ux_p0.rodata"
#endif

/* ============================================================================
 * 1. Pure-Integer Math, CRC32 & Dual-Model Q7->Q15 Cosine Matcher
 * ============================================================================ */

static uint32_t ep_crc32(const uint8_t *buf, uint32_t len) {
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

static uint32_t ep_isqrt_u64(uint64_t x) {
    uint64_t res = 0u;
    uint64_t bit = UINT64_C(1) << 62u;
    while (bit > x) bit >>= 2u;
    while (bit != 0u) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1u) + bit;
        } else {
            res >>= 1u;
        }
        bit >>= 2u;
    }
    return (uint32_t)res;
}

static int ep_vault_verify_crc(const Z8FaceVault *v) {
    if (!v || v->hdr.magic != Z8_FACE_VAULT_MAGIC ||
        v->hdr.version != Z8_FACE_VAULT_VERSION ||
        v->hdr.total_bytes != (uint32_t)sizeof(Z8FaceVault)) {
        return 0;
    }
    return (ep_crc32((const uint8_t *)v->entries, (uint32_t)sizeof(v->entries)) == v->hdr.crc32) ? 1 : 0;
}

void p0_gallery_init(P0GalleryLite *g, uint32_t embed_dim, uint32_t model_fp) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
    g->magic             = P0_GAL_MAGIC;
    g->embed_dim         = (embed_dim == 64u || embed_dim == 128u) ? embed_dim : 128u;
    g->model_fingerprint = model_fp;
    p0_gallery_seal_crc(g);
}

void p0_gallery_seal_crc(P0GalleryLite *g) {
    if (!g) return;
    g->magic = P0_GAL_MAGIC;
    g->crc32 = ep_crc32((const uint8_t *)g->persons, (uint32_t)sizeof(g->persons));
}

int p0_gallery_verify_crc(const P0GalleryLite *g) {
    if (!g || g->magic != P0_GAL_MAGIC || g->person_count > P0_GAL_MAX_PERSONS) return 0;
    uint32_t calc = ep_crc32((const uint8_t *)g->persons, (uint32_t)sizeof(g->persons));
    return (calc == g->crc32) ? 1 : 0;
}

static uint32_t ep_count_core_slots_gal(const P0GalPerson *p) {
    if (!p) return 0u;
    uint32_t mask = 0u;
    for (uint32_t j = 0u; j < p->template_count && j < P0_GAL_MAX_TEMPLATES; ++j) {
        mask |= 1u << (p->pose_tags[j] & P0_TAG_POSE_MASK);
    }
    uint32_t cnt = 0u;
    for (uint32_t b = 0u; b < 4u; ++b) {
        if ((mask & (1u << b)) != 0u) cnt++;
    }
    return cnt;
}

int p0_gallery_upsert_dual(P0GalleryLite *g,
                           uint32_t       person_idx,
                           uint8_t        pose_slot,
                           const int8_t  *fn_emb,
                           const int8_t  *a1a_emb,
                           const char    *label_opt) {
    if (!g || g->magic != P0_GAL_MAGIC || !fn_emb || !a1a_emb) return 0;
    if (person_idx >= P0_GAL_MAX_PERSONS || pose_slot >= 4u) return 0;
    if (person_idx > g->person_count) return 0;

    P0GalPerson *p = &g->persons[person_idx];
    int is_new = (person_idx == g->person_count) ? 1 : 0;
    if (is_new) {
        memset(p, 0, sizeof(*p));
        p->enabled = 1u;
        if (label_opt && label_opt[0] != '\0') {
            uint32_t i = 0u;
            for (; i < 15u && label_opt[i] != '\0'; ++i) p->label[i] = label_opt[i];
            p->label[i] = '\0';
        } else {
            p->label[0] = 'V'; p->label[1] = 'I'; p->label[2] = 'P';
            p->label[3] = ' '; p->label[4] = (char)('1' + person_idx);
            p->label[5] = '\0';
        }
        g->person_count++;
    }

    if ((uint32_t)p->template_count + 2u > P0_GAL_MAX_TEMPLATES) return 0;

    uint32_t dim = (g->embed_dim == 64u) ? 64u : 128u;
    uint32_t t0 = p->template_count;
    p->pose_tags[t0] = (uint8_t)(P0_TAG_BACKEND_FACENP | (pose_slot & P0_TAG_POSE_MASK));
    memset(p->templates[t0], 0, P0_GAL_EMBED_DIM);
    memcpy(p->templates[t0], fn_emb, dim);

    uint32_t t1 = t0 + 1u;
    p->pose_tags[t1] = (uint8_t)(P0_TAG_BACKEND_A1A | (pose_slot & P0_TAG_POSE_MASK));
    memcpy(p->templates[t1], a1a_emb, P0_GAL_EMBED_DIM);

    p->template_count = (uint8_t)(t0 + 2u);
    p->core_count     = (uint8_t)ep_count_core_slots_gal(p);
    g->gen++;
    p0_gallery_seal_crc(g);
    return 1;
}

int32_t p0_cosine_q7_to_q15(const int8_t *a, const int8_t *b, uint32_t dim) {
    if (!a || !b || dim == 0u || dim > P0_GAL_EMBED_DIM) return 0;
    int64_t dot = 0;
    uint64_t na = 0u, nb = 0u;
    for (uint32_t i = 0u; i < dim; ++i) {
        int32_t va = (int32_t)a[i];
        int32_t vb = (int32_t)b[i];
        dot += (int64_t)va * (int64_t)vb;
        na  += (uint64_t)((int64_t)va * (int64_t)va);
        nb  += (uint64_t)((int64_t)vb * (int64_t)vb);
    }
    if (na == 0u || nb == 0u) return 0;
    uint64_t denom = (uint64_t)ep_isqrt_u64(na) * (uint64_t)ep_isqrt_u64(nb);
    if (denom == 0u) return 0;
    int64_t q15 = (dot * 32768LL) / (int64_t)denom;
    if (q15 > 32767LL) q15 = 32767LL;
    if (q15 < -32768LL) q15 = -32768LL;
    return (int32_t)q15;
}

static int32_t ep_rank_backend(const P0GalleryLite *g,
                               const int8_t        *emb,
                               uint32_t             dim,
                               uint8_t              backend_tag,
                               int32_t             *out_top) {
    int32_t top = -32768;
    int32_t runner = -32768;
    int32_t best = -1;

    for (uint32_t p = 0u; p < g->person_count && p < P0_GAL_MAX_PERSONS; ++p) {
        const P0GalPerson *per = &g->persons[p];
        if (!per->enabled) continue;
        int32_t pbest = -32768;
        int has_tmpl = 0;
        for (uint32_t j = 0u; j < per->template_count && j < P0_GAL_MAX_TEMPLATES; ++j) {
            if ((per->pose_tags[j] & P0_TAG_BACKEND_MASK) != backend_tag) continue;
            int32_t s = p0_cosine_q7_to_q15(emb, per->templates[j], dim);
            if (!has_tmpl || s > pbest) {
                pbest = s;
                has_tmpl = 1;
            }
        }
        if (!has_tmpl) continue;
        if (pbest > top) {
            runner = top;
            top = pbest;
            best = (int32_t)p;
        } else if (pbest > runner) {
            runner = pbest;
        }
    }

    if (out_top) *out_top = top;
    if (best < 0 || top < P0_DUP_THRESH_Q15) return -1;
    if (runner > -32768 && (top - runner) < P0_DUP_MARGIN_Q15) return -2;
    return best;
}

/* Track 5 Tier-3: Same-template dual-model co-support gate.
 * Requires AT LEAST ONE single stored pose slot (0..3) of person `p` to satisfy
 * BOTH FACENP >= thresh AND A1A >= thresh simultaneously.
 * Rejects 100% of cross-template-split impostors (e.g., FN >= 0.55 only on slot #1,
 * A1A >= 0.55 only on slot #3). */
static int ep_same_template_dual_ok(const P0GalleryLite *g,
                                    uint32_t             person_idx,
                                    const int8_t        *fn_emb,
                                    uint32_t             fn_dim,
                                    const int8_t        *a1a_emb,
                                    int32_t              thresh_q15,
                                    int32_t             *out_fn_sim,
                                    int32_t             *out_a1a_sim) {
    if (!g || person_idx >= g->person_count || person_idx >= P0_GAL_MAX_PERSONS) return 0;
    const P0GalPerson *per = &g->persons[person_idx];
    if (!per->enabled || per->template_count == 0u) return 0;
    uint32_t tcnt = (per->template_count <= P0_GAL_MAX_TEMPLATES)
                  ? (uint32_t)per->template_count : P0_GAL_MAX_TEMPLATES;

    int     found = 0;
    int32_t best_min = -32768;
    int32_t best_fn  = -32768;
    int32_t best_a1a = -32768;

    for (uint32_t slot = 0u; slot < 4u; ++slot) {
        int     has_fn = 0, has_a1a = 0;
        int32_t s_fn = -32768, s_a1a = -32768;
        for (uint32_t j = 0u; j < tcnt; ++j) {
            uint8_t tag = per->pose_tags[j];
            if ((uint32_t)(tag & P0_TAG_POSE_MASK) != slot) continue;
            uint8_t btag = (uint8_t)(tag & P0_TAG_BACKEND_MASK);
            if (btag == P0_TAG_BACKEND_FACENP) {
                int32_t s = p0_cosine_q7_to_q15(fn_emb, per->templates[j], fn_dim);
                if (!has_fn || s > s_fn) { s_fn = s; has_fn = 1; }
            } else if (btag == P0_TAG_BACKEND_A1A) {
                int32_t s = p0_cosine_q7_to_q15(a1a_emb, per->templates[j], P0_GAL_EMBED_DIM);
                if (!has_a1a || s > s_a1a) { s_a1a = s; has_a1a = 1; }
            }
        }
        if (has_fn && has_a1a && s_fn >= thresh_q15 && s_a1a >= thresh_q15) {
            int32_t pmin = (s_fn < s_a1a) ? s_fn : s_a1a;
            if (!found || pmin > best_min) {
                found    = 1;
                best_min = pmin;
                best_fn  = s_fn;
                best_a1a = s_a1a;
            }
        }
    }

    if (found) {
        if (out_fn_sim)  *out_fn_sim  = best_fn;
        if (out_a1a_sim) *out_a1a_sim = best_a1a;
        return 1;
    }
    return 0;
}

int32_t p0_dual_model_match(const P0GalleryLite *gal,
                            const int8_t        *fn_emb,
                            uint32_t             fn_dim,
                            const int8_t        *a1a_emb,
                            uint32_t             pend_mask,
                            int32_t             *out_sim_q15,
                            P0MatchDetail       *out_detail) {
    P0MatchDetail d;
    memset(&d, 0, sizeof(d));
    d.fn_person = -2;
    d.a1a_person = -2;
    d.fn_sim_q15 = -32768;
    d.a1a_sim_q15 = -32768;
    d.fused_sim_q15 = 0;
    d.result = -2;

    if (out_sim_q15) *out_sim_q15 = 0;
    if (!gal || gal->magic != P0_GAL_MAGIC || gal->person_count > P0_GAL_MAX_PERSONS) {
        if (out_detail) *out_detail = d;
        return -2;
    }
    if (pend_mask != P0_PEND_MASK_BOTH || !fn_emb || !a1a_emb ||
        (gal->person_count > 0u && fn_dim != gal->embed_dim)) {
        if (out_detail) *out_detail = d;
        return -2;
    }

    /* Empty gallery: unconditionally new person (-1) */
    if (gal->person_count == 0u) {
        d.fn_person = -1;
        d.a1a_person = -1;
        d.result = -1;
        if (out_detail) *out_detail = d;
        return -1;
    }

    int32_t sf = -32768, sa = -32768;
    int32_t pf = ep_rank_backend(gal, fn_emb, fn_dim, P0_TAG_BACKEND_FACENP, &sf);
    int32_t pa = ep_rank_backend(gal, a1a_emb, P0_GAL_EMBED_DIM, P0_TAG_BACKEND_A1A, &sa);
    d.fn_person   = pf;
    d.a1a_person  = pa;
    d.fn_sim_q15  = sf;
    d.a1a_sim_q15 = sa;

    /* Fail-closed on ANY ambiguity or single-model disagreement! */
    if (pf == -2 || pa == -2 || pf != pa) {
        d.result = -2;
        if (out_detail) *out_detail = d;
        return -2;
    }
    if (pf == -1 && pa == -1) {
        d.result = -1;
        if (out_detail) *out_detail = d;
        return -1;
    }

    /* Tier-3 Same-Template Dual-Model Co-Support Gate:
     * Both models must agree on the SAME stored pose template slot (0..3)! */
    int32_t st_fn = -32768, st_a1a = -32768;
    if (!ep_same_template_dual_ok(gal, (uint32_t)pf, fn_emb, fn_dim, a1a_emb,
                                  P0_DUP_THRESH_Q15, &st_fn, &st_a1a)) {
        d.fused_sim_q15 = 0;
        d.result = -2;
        if (out_detail) *out_detail = d;
        return -2;
    }

    /* Both models agree on existing VIP pf (== pa) on the SAME stored template! */
    int32_t sim = (st_fn < st_a1a) ? st_fn : st_a1a;
    d.fn_sim_q15    = st_fn;
    d.a1a_sim_q15   = st_a1a;
    d.fused_sim_q15 = sim;
    d.result = pf;
    if (out_sim_q15) *out_sim_q15 = sim;
    if (out_detail) *out_detail = d;
    return pf;
}

/* ============================================================================
 * 2. Unified 3-Entry Planner (New vs Auto-Detect Supplement vs Explicit Target)
 * ============================================================================ */

static uint8_t ep_yaw_to_source(int16_t yaw_deg) {
    if (yaw_deg <= -16) return Z8_FSRC_LEFT;
    if (yaw_deg >= 16)  return Z8_FSRC_RIGHT;
    return Z8_FSRC_FRONT;
}

static uint32_t ep_pick_free_manual_slot(const P0GalleryLite *gal,
                                         const Z8FaceVault   *vault,
                                         uint32_t             vip_idx,
                                         uint8_t              cap_source,
                                         uint8_t             *out_core_count,
                                         uint8_t             *out_pose_slot) {
    const P0GalPerson *per = &gal->persons[vip_idx];
    uint32_t used = 1u; /* Anchor slot 0 is ALWAYS protected and never overwritten! */

    for (uint32_t j = 0u; j < per->template_count && j < P0_GAL_MAX_TEMPLATES; ++j) {
        used |= 1u << (per->pose_tags[j] & P0_TAG_POSE_MASK);
    }
    if (vault && vault->hdr.magic == Z8_FACE_VAULT_MAGIC) {
        for (uint32_t j = 1u; j < Z8_FACE_VAULT_CORE_SLOTS; ++j) {
            if (vault->entries[vip_idx][j].meta.valid) used |= 1u << j;
        }
    }

    uint8_t cnt = 0u;
    for (uint32_t b = 0u; b < 4u; ++b) {
        if ((used & (1u << b)) != 0u) cnt++;
    }
    if (out_core_count) *out_core_count = cnt;

    /* Gallery capacity guard: adding dual template (FN + A1A) needs +2 slots <= 8 */
    if ((uint32_t)per->template_count + 2u > P0_GAL_MAX_TEMPLATES) {
        return PBF_NO_SLOT;
    }

    /* Preferred manual slot 1..3 by yaw angle: Left->1, Right->2, Frontal/Other->3 */
    uint32_t preferred = (cap_source == Z8_FSRC_LEFT)  ? 1u :
                         (cap_source == Z8_FSRC_RIGHT) ? 2u : 3u;
    for (uint32_t step = 0u; step < 3u; ++step) {
        uint32_t pose = 1u + ((preferred - 1u + step) % 3u);
        if ((used & (1u << pose)) == 0u) {
            if (out_pose_slot) *out_pose_slot = (uint8_t)pose;
            return PBF_OK;
        }
    }
    return PBF_NO_SLOT;
}

uint32_t p0_enroll_plan_evaluate(const P0EnrollPlanInput *in,
                                 const P0GalleryLite     *gal,
                                 const Z8FaceVault       *vault,
                                 P0EnrollPlan            *out_plan) {
    if (!out_plan) return PBF_SOURCE;
    memset(out_plan, 0, sizeof(*out_plan));
    out_plan->decision     = (uint32_t)P0_PLAN_REJECT;
    out_plan->assigned_vip = -1;

    if (!in || !gal || !vault || in->source >= (uint32_t)P0_SRC_COUNT) {
        out_plan->err_code = PBF_SOURCE;
        return PBF_SOURCE;
    }
    if (in->pend_mask != P0_PEND_MASK_BOTH || !in->loaded_facenp_fp || in->facenp_pcs_bad ||
        (gal->person_count > 0u && gal->embed_dim != in->pend_fn_dim)) {
        out_plan->err_code = PBF_MODEL;
        return PBF_MODEL;
    }

    uint8_t cap_src = ep_yaw_to_source(in->yaw_deg);

    /* Case A: New registration entry (target_slot < 0) */
    if (in->target_slot < 0) {
        /* Fail-closed on single-model disagreement / ambiguity — NEVER mis-merge! */
        if (in->dup_slot == -2) {
            out_plan->err_code = PBF_DUP_CONFLICT;
            return PBF_DUP_CONFLICT;
        }
        /* Genuinely new person (dup == -1) */
        if (in->dup_slot == -1) {
            if (gal->person_count >= P0_GAL_MAX_PERSONS) {
                out_plan->err_code = PBF_FULL;
                return PBF_FULL;
            }
            out_plan->decision            = (uint32_t)P0_PLAN_CONFIRM_NEW;
            out_plan->err_code            = PBF_OK;
            out_plan->assigned_vip        = (int32_t)gal->person_count;
            out_plan->pose_slot           = 0u; /* Frontal / initial anchor */
            out_plan->pose_source         = cap_src;
            out_plan->existing_core_count = 0u;
            out_plan->auto_detected       = 0u;
            out_plan->sim_q15             = 0;
            return PBF_OK;
        }

        /* Auto-detected existing person (dup == k, BOTH FACENP V3 + A1A agree!) */
        uint32_t k = (uint32_t)in->dup_slot;
        if (k >= P0_GAL_MAX_PERSONS || k >= gal->person_count || !gal->persons[k].enabled) {
            out_plan->err_code = PBF_CHANGED;
            return PBF_CHANGED;
        }
        if (gal->model_fingerprint != in->loaded_facenp_fp &&
            ((gal->trusted_person_mask & (1u << k)) == 0u)) {
            out_plan->assigned_vip = (int32_t)k;
            out_plan->err_code     = PBF_UNTRUSTED;
            return PBF_UNTRUSTED;
        }

        uint8_t core_cnt = 0u, chosen_pose = 0u;
        uint32_t serr = ep_pick_free_manual_slot(gal, vault, k, cap_src, &core_cnt, &chosen_pose);
        out_plan->assigned_vip        = (int32_t)k;
        out_plan->existing_core_count = core_cnt;
        out_plan->auto_detected       = 1u;
        out_plan->sim_q15             = in->dup_sim_q15;
        if (serr != PBF_OK) {
            out_plan->err_code = serr; /* PBF_NO_SLOT -> clear "样本已满 (4/4)" notice */
            return serr;
        }

        out_plan->decision    = (uint32_t)P0_PLAN_CONFIRM_AUTO_SUPP;
        out_plan->err_code    = PBF_OK;
        out_plan->pose_slot   = chosen_pose;
        out_plan->pose_source = (cap_src == Z8_FSRC_FRONT) ? Z8_FSRC_EXTRA : cap_src;
        return PBF_OK;
    }

    /* Case B: Explicit target-VIP supplement mode (target_slot == 0..7) */
    uint32_t k = (uint32_t)in->target_slot;
    if (k >= P0_GAL_MAX_PERSONS || k >= gal->person_count || !gal->persons[k].enabled) {
        out_plan->err_code = PBF_CHANGED;
        return PBF_CHANGED;
    }
    out_plan->assigned_vip = (int32_t)k;
    if (gal->model_fingerprint != in->loaded_facenp_fp &&
        ((gal->trusted_person_mask & (1u << k)) == 0u)) {
        out_plan->err_code = PBF_UNTRUSTED;
        return PBF_UNTRUSTED;
    }
    /* Strictly verify extracted face matches target VIP k under BOTH models! */
    if (in->dup_slot != (int32_t)k) {
        out_plan->err_code = PBF_WRONG_VIP;
        return PBF_WRONG_VIP;
    }

    uint8_t core_cnt = 0u, chosen_pose = 0u;
    uint32_t serr = ep_pick_free_manual_slot(gal, vault, k, cap_src, &core_cnt, &chosen_pose);
    out_plan->existing_core_count = core_cnt;
    out_plan->sim_q15             = in->dup_sim_q15;
    if (serr != PBF_OK) {
        out_plan->err_code = serr;
        return serr;
    }

    out_plan->decision    = (uint32_t)P0_PLAN_CONFIRM_EXPLICIT_SUPP;
    out_plan->err_code    = PBF_OK;
    out_plan->pose_slot   = chosen_pose;
    out_plan->pose_source = (cap_src == Z8_FSRC_FRONT) ? Z8_FSRC_EXTRA : cap_src;
    return PBF_OK;
}

/* ============================================================================
 * 3. Session Controller (Begin -> Extract -> Confirm / Commit / Cancel)
 * ============================================================================ */

void p0_enroll_session_begin(P0EnrollSession     *sess,
                             uint32_t             source,
                             int32_t              target_slot,
                             const P0GalleryLite *gal,
                             const Z8FaceVault   *vault) {
    if (!sess) return;
    memset(sess, 0, sizeof(*sess));
    sess->phase           = (uint32_t)P0_SESS_FRAMING;
    sess->source          = (source < (uint32_t)P0_SRC_COUNT) ? source : (uint32_t)P0_SRC_PHOTO_CAPTURE;
    sess->target_slot     = (target_slot >= 0 && target_slot < (int32_t)P0_GAL_MAX_PERSONS) ? target_slot : -1;
    sess->start_gal_gen   = gal   ? gal->gen       : 0u;
    sess->start_vault_seq = vault ? vault->hdr.seq : 0u;
    sess->plan.assigned_vip = -1;
}

uint32_t p0_enroll_session_on_extracted(P0EnrollSession     *sess,
                                        const P0GalleryLite *gal,
                                        const Z8FaceVault   *vault,
                                        const int8_t        *fn_emb,
                                        uint32_t             fn_dim,
                                        const int8_t        *a1a_emb,
                                        uint32_t             pend_mask,
                                        uint32_t             loaded_facenp_fp,
                                        uint8_t              facenp_pcs_bad,
                                        int16_t              yaw_deg,
                                        uint16_t             sharpness,
                                        uint16_t             face_px,
                                        uint8_t              flip_err_q8,
                                        uint8_t              eye_std_min,
                                        const uint16_t       thumb_64x64[Z8_FACE_THUMB_PIXELS]) {
    if (!sess || !gal || !vault) return PBF_SOURCE;

    if (!p0_gallery_verify_crc(gal) || !ep_vault_verify_crc(vault)) {
        sess->phase    = (uint32_t)P0_SESS_ERROR;
        sess->err_code = PBF_SAVE;
        return PBF_SAVE;
    }
    if (gal->gen != sess->start_gal_gen || vault->hdr.seq != sess->start_vault_seq) {
        sess->phase    = (uint32_t)P0_SESS_ERROR;
        sess->err_code = PBF_CHANGED;
        return PBF_CHANGED;
    }

    int32_t dup_sim = 0;
    int32_t dup_slot = p0_dual_model_match(gal, fn_emb, fn_dim, a1a_emb, pend_mask,
                                           &dup_sim, &sess->match);

    P0EnrollPlanInput pi;
    memset(&pi, 0, sizeof(pi));
    pi.source           = sess->source;
    pi.target_slot      = sess->target_slot;
    pi.pend_mask        = pend_mask;
    pi.pend_fn_dim      = fn_dim;
    pi.loaded_facenp_fp = loaded_facenp_fp;
    pi.facenp_pcs_bad   = facenp_pcs_bad;
    pi.yaw_deg          = yaw_deg;
    pi.dup_slot         = dup_slot;
    pi.dup_sim_q15      = dup_sim;

    uint32_t rc = p0_enroll_plan_evaluate(&pi, gal, vault, &sess->plan);
    sess->err_code = rc;
    if (rc != PBF_OK) {
        sess->phase     = (uint32_t)P0_SESS_ERROR;
        sess->pend_mask = 0u;
        return rc;
    }

    /* Stage pending dual embeddings & aligned 64x64 thumbnail until user confirms */
    uint32_t dim = (fn_dim <= P0_GAL_EMBED_DIM) ? fn_dim : P0_GAL_EMBED_DIM;
    memset(sess->pend_fn, 0, sizeof(sess->pend_fn));
    memcpy(sess->pend_fn, fn_emb, dim);
    memcpy(sess->pend_a1a, a1a_emb, P0_GAL_EMBED_DIM);
    if (thumb_64x64) {
        memcpy(sess->thumb_rgb565, thumb_64x64, sizeof(sess->thumb_rgb565));
    } else {
        memset(sess->thumb_rgb565, 0, sizeof(sess->thumb_rgb565));
    }
    sess->pend_mask        = pend_mask;
    sess->pend_fn_dim      = fn_dim;
    sess->loaded_facenp_fp = loaded_facenp_fp;
    sess->yaw_deg          = yaw_deg;
    sess->sharpness        = sharpness;
    sess->face_px          = face_px;
    sess->flip_err_q8      = flip_err_q8;
    sess->eye_std_min      = eye_std_min;

    if (sess->plan.decision == (uint32_t)P0_PLAN_CONFIRM_NEW) {
        sess->phase = (uint32_t)P0_SESS_CONFIRM_NEW;
    } else if (sess->plan.decision == (uint32_t)P0_PLAN_CONFIRM_AUTO_SUPP) {
        sess->phase = (uint32_t)P0_SESS_CONFIRM_AUTO_SUPP;
    } else {
        sess->phase = (uint32_t)P0_SESS_CONFIRM_EXPLICIT_SUPP;
    }
    return PBF_OK;
}

uint32_t p0_enroll_session_confirm(P0EnrollSession *sess,
                                   P0GalleryLite   *gal,
                                   Z8FaceVault     *vault,
                                   int              confirm_ok) {
    if (!sess) return PBF_SOURCE;

    if (!confirm_ok) {
        /* MENU cancel: zero pending secrets, mutate nothing, clean return to IDLE */
        sess->pend_mask = 0u;
        sess->phase     = (uint32_t)P0_SESS_IDLE;
        sess->err_code  = PBF_OK;
        return PBF_OK;
    }

    if (sess->phase != (uint32_t)P0_SESS_CONFIRM_NEW &&
        sess->phase != (uint32_t)P0_SESS_CONFIRM_AUTO_SUPP &&
        sess->phase != (uint32_t)P0_SESS_CONFIRM_EXPLICIT_SUPP) {
        return PBF_BUSY;
    }
    if (!gal || !vault || !p0_gallery_verify_crc(gal) || !ep_vault_verify_crc(vault)) {
        sess->phase = (uint32_t)P0_SESS_ERROR;
        sess->err_code = PBF_SAVE;
        return PBF_SAVE;
    }
    if (gal->gen != sess->start_gal_gen || vault->hdr.seq != sess->start_vault_seq) {
        sess->pend_mask = 0u;
        sess->phase     = (uint32_t)P0_SESS_ERROR;
        sess->err_code  = PBF_CHANGED;
        return PBF_CHANGED;
    }

    /* Re-verify dual-model consensus & plan right at commit boundary! */
    int32_t sim = 0;
    int32_t dup = p0_dual_model_match(gal, sess->pend_fn, sess->pend_fn_dim,
                                      sess->pend_a1a, sess->pend_mask, &sim, (P0MatchDetail *)0);
    P0EnrollPlanInput pi;
    memset(&pi, 0, sizeof(pi));
    pi.source           = sess->source;
    pi.target_slot      = sess->target_slot;
    pi.pend_mask        = sess->pend_mask;
    pi.pend_fn_dim      = sess->pend_fn_dim;
    pi.loaded_facenp_fp = sess->loaded_facenp_fp;
    pi.facenp_pcs_bad   = 0u;
    pi.yaw_deg          = sess->yaw_deg;
    pi.dup_slot         = dup;
    pi.dup_sim_q15      = sim;

    P0EnrollPlan recheck;
    uint32_t rc = p0_enroll_plan_evaluate(&pi, gal, vault, &recheck);
    if (rc != PBF_OK ||
        recheck.decision != sess->plan.decision ||
        recheck.assigned_vip != sess->plan.assigned_vip ||
        recheck.pose_slot != sess->plan.pose_slot) {
        sess->pend_mask = 0u;
        sess->phase     = (uint32_t)P0_SESS_ERROR;
        sess->err_code  = (rc != PBF_OK) ? rc : PBF_CHANGED;
        return sess->err_code;
    }

    uint32_t vip = (uint32_t)recheck.assigned_vip;
    uint8_t  pslot = recheck.pose_slot;

    if (!p0_gallery_upsert_dual(gal, vip, pslot, sess->pend_fn, sess->pend_a1a, (const char *)0)) {
        sess->pend_mask = 0u;
        sess->phase     = (uint32_t)P0_SESS_ERROR;
        sess->err_code  = PBF_SAVE;
        return PBF_SAVE;
    }

    /* Record 64x64 thumbnail + metadata into Z8FaceVault (without touching slot 0 on supplement) */
    Z8FaceSampleMeta meta;
    memset(&meta, 0, sizeof(meta));
    meta.valid          = 1u;
    meta.source         = recheck.pose_source;
    meta.focus_flags    = Z8_FSF_LAND5_OK | Z8_FSF_OCCL_PASS |
                          Z8_FSF_HAS_FACENP | Z8_FSF_HAS_A1A | Z8_FSF_MANUAL_CAP;
    meta.sharpness      = sess->sharpness > 999u ? 999u : sess->sharpness;
    meta.face_px        = sess->face_px;
    meta.yaw_deg        = sess->yaw_deg;
    meta.anchor_sim_q15 = (pslot == 0u) ? 32767 : (int16_t)sim;
    meta.flip_err_q8    = sess->flip_err_q8;
    meta.eye_std_min    = sess->eye_std_min;

    Z8FaceSampleEntry *e = &vault->entries[vip][pslot];
    vault->hdr.capture_seq++;
    meta.capture_seq   = vault->hdr.capture_seq;
    meta.quality_grade = (meta.sharpness >= 90u) ? Z8_FGRADE_EXCELLENT : Z8_FGRADE_GOOD;
    e->meta = meta;
    memcpy(e->rgb565, sess->thumb_rgb565, sizeof(e->rgb565));
    vault->hdr.seq++;
    vault->hdr.magic       = Z8_FACE_VAULT_MAGIC;
    vault->hdr.version     = Z8_FACE_VAULT_VERSION;
    vault->hdr.total_bytes = (uint32_t)sizeof(Z8FaceVault);
    vault->hdr.crc32       = ep_crc32((const uint8_t *)vault->entries, (uint32_t)sizeof(vault->entries));

    sess->pend_mask = 0u;
    sess->phase     = (uint32_t)P0_SESS_DONE;
    sess->err_code  = PBF_OK;
    return PBF_OK;
}

/* ============================================================================
 * 4. 600x380 RGBA8888 Avatar Confirm & Auto-Supplement Renderer
 * ============================================================================ */

static inline void ep_set_px(uint8_t *rgba, int32_t x, int32_t y,
                             uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= (int32_t)P0_GRID_W || y >= (int32_t)P0_GRID_H) return;
    uint8_t *p = rgba + ((uint32_t)y * P0_GRID_W + (uint32_t)x) * 4u;
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

static void ep_fill_rect(uint8_t *rgba, int32_t x0, int32_t y0, int32_t w, int32_t h,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (w <= 0 || h <= 0) return;
    int32_t x1 = x0 + w, y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)P0_GRID_W) x1 = (int32_t)P0_GRID_W;
    if (y1 > (int32_t)P0_GRID_H) y1 = (int32_t)P0_GRID_H;
    for (int32_t y = y0; y < y1; ++y) {
        uint8_t *p = rgba + ((uint32_t)y * P0_GRID_W + (uint32_t)x0) * 4u;
        for (int32_t x = x0; x < x1; ++x) {
            p[0] = r; p[1] = g; p[2] = b; p[3] = a;
            p += 4u;
        }
    }
}

static void ep_stroke_rect(uint8_t *rgba, int32_t x0, int32_t y0, int32_t w, int32_t h,
                           int32_t thick, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    ep_fill_rect(rgba, x0, y0, w, thick, r, g, b, a);
    ep_fill_rect(rgba, x0, y0 + h - thick, w, thick, r, g, b, a);
    ep_fill_rect(rgba, x0, y0 + thick, thick, h - thick * 2, r, g, b, a);
    ep_fill_rect(rgba, x0 + w - thick, y0 + thick, thick, h - thick * 2, r, g, b, a);
}

static inline void ep_rgb565_to_rgb8(uint16_t px, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t r5 = (px >> 11u) & 31u;
    uint32_t g6 = (px >> 5u)  & 63u;
    uint32_t b5 = px & 31u;
    *r = (uint8_t)((r5 << 3u) | (r5 >> 2u));
    *g = (uint8_t)((g6 << 2u) | (g6 >> 4u));
    *b = (uint8_t)((b5 << 3u) | (b5 >> 2u));
}

static void ep_blit_rgb565(uint8_t *rgba, const uint16_t *src, uint32_t sw, uint32_t sh,
                           int32_t dst_x, int32_t dst_y, int32_t dw, int32_t dh) {
    if (!src || sw < 2u || sh < 2u || dw <= 0 || dh <= 0) return;
    int32_t dx = ((int32_t)sw * 65536) / dw;
    int32_t dy = ((int32_t)sh * 65536) / dh;
    int32_t max_x_q8 = ((int32_t)sw - 1) * 256;
    int32_t max_y_q8 = ((int32_t)sh - 1) * 256;
    int32_t sy = (dy >> 1) - 32768;

    for (int32_t j = 0; j < dh; ++j, sy += dy) {
        int32_t sy_q8 = sy >> 8;
        if (sy_q8 < 0) sy_q8 = 0;
        if (sy_q8 > max_y_q8) sy_q8 = max_y_q8;
        int32_t y0 = sy_q8 >> 8, fy = sy_q8 & 255;
        int32_t y1 = (y0 + 1 < (int32_t)sh) ? (y0 + 1) : y0;
        int32_t wy0 = 256 - fy;
        const uint16_t *row0 = src + (uint32_t)y0 * sw;
        const uint16_t *row1 = src + (uint32_t)y1 * sw;

        int32_t sx = (dx >> 1) - 32768;
        for (int32_t i = 0; i < dw; ++i, sx += dx) {
            int32_t sx_q8 = sx >> 8;
            if (sx_q8 < 0) sx_q8 = 0;
            if (sx_q8 > max_x_q8) sx_q8 = max_x_q8;
            int32_t x0 = sx_q8 >> 8, fx = sx_q8 & 255;
            int32_t x1 = (x0 + 1 < (int32_t)sw) ? (x0 + 1) : x0;
            int32_t wx0 = 256 - fx;

            uint8_t r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
            ep_rgb565_to_rgb8(row0[x0], &r00, &g00, &b00);
            ep_rgb565_to_rgb8(row0[x1], &r01, &g01, &b01);
            ep_rgb565_to_rgb8(row1[x0], &r10, &g10, &b10);
            ep_rgb565_to_rgb8(row1[x1], &r11, &g11, &b11);
            int32_t rt = (int32_t)r00 * wx0 + (int32_t)r01 * fx;
            int32_t rb = (int32_t)r10 * wx0 + (int32_t)r11 * fx;
            int32_t gt = (int32_t)g00 * wx0 + (int32_t)g01 * fx;
            int32_t gb = (int32_t)g10 * wx0 + (int32_t)g11 * fx;
            int32_t bt = (int32_t)b00 * wx0 + (int32_t)b01 * fx;
            int32_t bb = (int32_t)b10 * wx0 + (int32_t)b11 * fx;
            ep_set_px(rgba, dst_x + i, dst_y + j,
                      (uint8_t)((rt * wy0 + rb * fy + 32768) >> 16),
                      (uint8_t)((gt * wy0 + gb * fy + 32768) >> 16),
                      (uint8_t)((bt * wy0 + bb * fy + 32768) >> 16), 255u);
        }
    }
}

typedef struct ep_str {
    char     buf[96];
    uint32_t len;
} EpStr;

static void estr_init(EpStr *s) { s->len = 0u; s->buf[0] = '\0'; }
static void estr_cat(EpStr *s, const char *t) {
    if (!t) return;
    while (*t && s->len + 1u < sizeof(s->buf)) s->buf[s->len++] = *t++;
    s->buf[s->len] = '\0';
}
static void estr_u32(EpStr *s, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) tmp[n++] = '0';
    else { while (v > 0u && n < 11u) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } }
    while (n > 0u && s->len + 1u < sizeof(s->buf)) s->buf[s->len++] = tmp[--n];
    s->buf[s->len] = '\0';
}

static void ep_draw_text_center(uint8_t *rgba, int32_t cx, int32_t y, int32_t max_w,
                                const char *s, uint8_t r, uint8_t g, uint8_t b) {
    int32_t tw = (int32_t)z8_font20_measure_utf8(s, 0);
    int32_t track = (tw > max_w) ? -1 : 0;
    if (track < 0) tw = (int32_t)z8_font20_measure_utf8(s, track);
    int32_t x = cx - (tw / 2);
    if (x < 8) x = 8;
    z8_font20_draw_utf8_buf(rgba, P0_GRID_W, P0_GRID_H, x, y, (int32_t)P0_GRID_W - 8,
                            s, track, r, g, b);
}

static const char *ep_pose_name(uint8_t src) {
    if (src == Z8_FSRC_LEFT)  return P0_F20_POSE_LEFT;
    if (src == Z8_FSRC_RIGHT) return P0_F20_POSE_RIGHT;
    if (src == Z8_FSRC_FRONT) return P0_F20_POSE_FRONT;
    return P0_F20_POSE_EXTRA;
}

static const char *ep_source_tag(uint32_t src) {
    if (src == (uint32_t)P0_SRC_ALBUM)       return P0_F20_SRC_ALBUM;
    if (src == (uint32_t)P0_SRC_LIVE_DIRECT) return P0_F20_SRC_LIVE_NEW;
    return P0_F20_SRC_PHOTO_NEW;
}

static const char *ep_err_text(uint32_t err) {
    switch (err) {
        case PBF_NOFACE:       return P0_F20_ERR_NOFACE;
        case PBF_MULTI_FACE:   return P0_F20_ERR_MULTI;
        case PBF_Q_SMALL:      return P0_F20_ERR_SMALL;
        case PBF_Q_CROP:       return P0_F20_ERR_CROP;
        case PBF_Q_BLUR:       return P0_F20_ERR_BLUR;
        case PBF_Q_POSE:       return P0_F20_ERR_POSE;
        case PBF_Q_EYE:        return P0_F20_ERR_EYE;
        case PBF_Q_LM:         return P0_F20_ERR_LM;
        case PBF_Q_VERIFY:     return P0_F20_ERR_VERIFY;
        case PBF_NO_SLOT:      return P0_F20_ERR_NO_SLOT;
        case PBF_FULL:         return P0_F20_ERR_FULL;
        case PBF_DUP_CONFLICT: return P0_F20_ERR_CONFLICT;
        case PBF_WRONG_VIP:    return P0_F20_ERR_WRONG_VIP;
        case PBF_UNTRUSTED:    return P0_F20_ERR_UNTRUSTED;
        case PBF_SAVE:         return P0_F20_ERR_SAVE;
        default:               return P0_F20_ERR_GENERIC;
    }
}

void p0_enroll_confirm_render_view_rgba(const P0ConfirmView *view,
                                        const Z8FaceVault   *vault,
                                        const uint16_t      *extracted_rgb565,
                                        uint16_t             ext_w,
                                        uint16_t             ext_h,
                                        uint8_t             *rgba_out) {
    if (!rgba_out) return;
    memset(rgba_out, 0, P0_GRID_BYTES);
    if (!view) return;

    const int32_t W = (int32_t)P0_GRID_W;
    const int32_t H = (int32_t)P0_GRID_H;
    const uint8_t y_r = 251u, y_g = 214u, y_b = 36u;
    const uint8_t s_r = 56u,  s_g = 180u, s_b = 255u;

    /* Nikon dark-charcoal chrome */
    ep_fill_rect(rgba_out, 0, 0, W, H, 26u, 26u, 26u, 255u);
    ep_fill_rect(rgba_out, 0, 0, W, 43, 43u, 43u, 43u, 255u);
    ep_fill_rect(rgba_out, 0, 43, W, 2, 0u, 0u, 0u, 255u);

    const uint16_t *ext_px = extracted_rgb565;
    uint32_t ew = (extracted_rgb565 && ext_w >= 16u) ? ext_w : Z8_FACE_THUMB_W;
    uint32_t eh = (extracted_rgb565 && ext_h >= 16u) ? ext_h : Z8_FACE_THUMB_H;

    if (view->phase == (uint32_t)P0_SESS_CONFIRM_NEW) {
        /* Header: 人物注册 (left) + source badge (right) */
        z8_font20_draw_utf8_buf(rgba_out, P0_GRID_W, P0_GRID_H, 18, 12, 340,
                                P0_F20_CFM_NEW_TITLE, 0, 255u, 255u, 255u);
        const char *stag = ep_source_tag(view->source);
        uint32_t sw = z8_font20_measure_utf8(stag, 0);
        z8_font20_draw_utf8_buf(rgba_out, P0_GRID_W, P0_GRID_H, W - 18 - (int32_t)sw, 12,
                                W - 10, stag, 0, 196u, 196u, 196u);

        /* Centered aligned avatar (192x192) */
        const int32_t ax = 204, ay = 62, asz = 192;
        ep_fill_rect(rgba_out, ax - 3, ay - 3, asz + 6, asz + 6, 48u, 48u, 48u, 255u);
        if (ext_px) {
            ep_blit_rgb565(rgba_out, ext_px, ew, eh, ax, ay, asz, asz);
        }
        ep_stroke_rect(rgba_out, ax - 2, ay - 2, asz + 4, asz + 4, 2, y_r, y_g, y_b, 255u);

        /* Assigned VIP N label + pose badge */
        EpStr vip;
        estr_init(&vip);
        estr_cat(&vip, "VIP ");
        estr_u32(&vip, (view->plan.assigned_vip >= 0) ? (uint32_t)view->plan.assigned_vip + 1u : 1u);
        estr_cat(&vip, "  ·  ");
        estr_cat(&vip, ep_pose_name(view->plan.pose_source));
        ep_draw_text_center(rgba_out, W / 2, 268, 520, vip.buf, 255u, 255u, 255u);

        /* Bottom action buttons: MENU 取消 (outlined) | OK 注册 (Nikon yellow fill) */
        ep_fill_rect(rgba_out, 76, 308, 210, 48, 38u, 38u, 38u, 255u);
        ep_stroke_rect(rgba_out, 76, 308, 210, 48, 2, 168u, 168u, 168u, 255u);
        ep_draw_text_center(rgba_out, 181, 322, 196, P0_F20_CFM_BTN_CANCEL, 240u, 240u, 240u);

        ep_fill_rect(rgba_out, 314, 308, 210, 48, y_r, y_g, y_b, 255u);
        ep_draw_text_center(rgba_out, 419, 322, 196, P0_F20_CFM_BTN_REG, 0u, 0u, 0u);
        return;
    }

    if (view->phase == (uint32_t)P0_SESS_CONFIRM_AUTO_SUPP ||
        view->phase == (uint32_t)P0_SESS_CONFIRM_EXPLICIT_SUPP) {
        int is_auto = (view->phase == (uint32_t)P0_SESS_CONFIRM_AUTO_SUPP) ? 1 : 0;
        const char *htitle = is_auto ? P0_F20_CFM_AUTO_TITLE : P0_F20_CFM_EXP_TITLE;
        z8_font20_draw_utf8_buf(rgba_out, P0_GRID_W, P0_GRID_H, 18, 12, 430,
                                htitle, 0, y_r, y_g, y_b);

        uint32_t vip_idx = (view->plan.assigned_vip >= 0 && view->plan.assigned_vip < 8)
                         ? (uint32_t)view->plan.assigned_vip : 0u;
        uint32_t cur_cnt = view->plan.existing_core_count;
        if (cur_cnt > 4u) cur_cnt = 4u;

        /* Header right: VIP N  m/4 */
        EpStr rstat;
        estr_init(&rstat);
        estr_cat(&rstat, "VIP ");
        estr_u32(&rstat, vip_idx + 1u);
        estr_cat(&rstat, "  ");
        estr_u32(&rstat, cur_cnt);
        estr_cat(&rstat, "/4");
        uint32_t rsw = z8_font20_measure_utf8(rstat.buf, 0);
        z8_font20_draw_utf8_buf(rgba_out, P0_GRID_W, P0_GRID_H, W - 18 - (int32_t)rsw, 12,
                                W - 10, rstat.buf, 0, s_r, s_g, s_b);

        /* Left card: Existing VIP anchor thumbnail from Z8FaceVault (156x156) */
        const int32_t lx = 74, rx = 370, cy = 70, csz = 156;
        ep_fill_rect(rgba_out, lx - 3, cy - 3, csz + 6, csz + 6, 38u, 38u, 38u, 255u);
        const uint16_t *existing_px = (const uint16_t *)0;
        if (vault && vault->hdr.magic == Z8_FACE_VAULT_MAGIC &&
            vault->entries[vip_idx][0].meta.valid) {
            existing_px = vault->entries[vip_idx][0].rgb565;
        }
        if (existing_px) {
            ep_blit_rgb565(rgba_out, existing_px, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, lx, cy, csz, csz);
        } else {
            ep_fill_rect(rgba_out, lx, cy, csz, csz, 18u, 18u, 18u, 255u);
            ep_draw_text_center(rgba_out, lx + csz / 2, cy + 68, csz, P0_F20_NO_PHOTO, 180u, 180u, 180u);
        }
        ep_stroke_rect(rgba_out, lx - 2, cy - 2, csz + 4, csz + 4, 2, s_r, s_g, s_b, 255u);

        EpStr left_cap;
        estr_init(&left_cap);
        estr_cat(&left_cap, "VIP ");
        estr_u32(&left_cap, vip_idx + 1u);
        estr_cat(&left_cap, " · ");
        estr_u32(&left_cap, cur_cnt);
        estr_cat(&left_cap, "/4");
        ep_draw_text_center(rgba_out, lx + csz / 2, cy + csz + 10, 190, left_cap.buf, s_r, s_g, s_b);

        /* Center bridge indicator: match similarity + '+' / arrow */
        ep_draw_text_center(rgba_out, W / 2, cy + 56, 120, "◀  +", y_r, y_g, y_b);
        if (view->plan.sim_q15 > 0) {
            int32_t pct = (view->plan.sim_q15 * 100 + 16384) / 32768;
            if (pct > 100) pct = 100;
            EpStr sim_s;
            estr_init(&sim_s);
            estr_u32(&sim_s, (uint32_t)pct);
            estr_cat(&sim_s, "%");
            ep_draw_text_center(rgba_out, W / 2, cy + 88, 100, sim_s.buf, 200u, 200u, 200u);
        }

        /* Right card: Newly extracted aligned avatar (156x156) */
        ep_fill_rect(rgba_out, rx - 3, cy - 3, csz + 6, csz + 6, 38u, 38u, 38u, 255u);
        if (ext_px) {
            ep_blit_rgb565(rgba_out, ext_px, ew, eh, rx, cy, csz, csz);
        }
        ep_stroke_rect(rgba_out, rx - 2, cy - 2, csz + 4, csz + 4, 2, y_r, y_g, y_b, 255u);

        EpStr right_cap;
        estr_init(&right_cap);
        estr_cat(&right_cap, "新样本 · ");
        estr_cat(&right_cap, ep_pose_name(view->plan.pose_source));
        ep_draw_text_center(rgba_out, rx + csz / 2, cy + csz + 10, 190, right_cap.buf, y_r, y_g, y_b);

        /* Subtle anchor-protection reassurance line */
        ep_draw_text_center(rgba_out, W / 2, 270, 560, P0_F20_CFM_AUTO_HINT, 196u, 196u, 196u);

        /* Bottom buttons: MENU 取消 | OK 补充样本 */
        ep_fill_rect(rgba_out, 76, 308, 210, 48, 38u, 38u, 38u, 255u);
        ep_stroke_rect(rgba_out, 76, 308, 210, 48, 2, 168u, 168u, 168u, 255u);
        ep_draw_text_center(rgba_out, 181, 322, 196, P0_F20_CFM_BTN_CANCEL, 240u, 240u, 240u);

        ep_fill_rect(rgba_out, 314, 308, 210, 48, y_r, y_g, y_b, 255u);
        ep_draw_text_center(rgba_out, 419, 322, 196, P0_F20_CFM_BTN_ADD, 0u, 0u, 0u);
        return;
    }

    if (view->phase == (uint32_t)P0_SESS_DONE) {
        z8_font20_draw_utf8_buf(rgba_out, P0_GRID_W, P0_GRID_H, 18, 12, 340,
                                P0_F20_CFM_NEW_TITLE, 0, 255u, 255u, 255u);
        ep_draw_text_center(rgba_out, W / 2, 148, 520, P0_F20_CFM_SAVED, 40u, 236u, 112u);
        if (view->plan.assigned_vip >= 0) {
            EpStr v;
            estr_init(&v);
            estr_cat(&v, "VIP ");
            estr_u32(&v, (uint32_t)view->plan.assigned_vip + 1u);
            ep_draw_text_center(rgba_out, W / 2, 190, 520, v.buf, 255u, 255u, 255u);
        }
        ep_fill_rect(rgba_out, 195, 296, 210, 48, y_r, y_g, y_b, 255u);
        ep_draw_text_center(rgba_out, W / 2, 310, 196, P0_F20_CFM_BTN_CLOSE, 0u, 0u, 0u);
        return;
    }

    /* Error state (including clear 样本已满 (4/4), 双模型不匹配, 检测到多人, 未检测到人脸) */
    z8_font20_draw_utf8_buf(rgba_out, P0_GRID_W, P0_GRID_H, 18, 12, 340,
                            P0_F20_CFM_NEW_TITLE, 0, 255u, 255u, 255u);
    ep_draw_text_center(rgba_out, W / 2, 146, 540, ep_err_text(view->err_code), y_r, y_g, y_b);
    if (view->err_code == PBF_NO_SLOT && view->plan.assigned_vip >= 0) {
        EpStr sub;
        estr_init(&sub);
        estr_cat(&sub, "VIP ");
        estr_u32(&sub, (uint32_t)view->plan.assigned_vip + 1u);
        estr_cat(&sub, "  ");
        estr_cat(&sub, P0_F20_ERR_NO_SLOT);
        ep_draw_text_center(rgba_out, W / 2, 192, 540, sub.buf, 224u, 224u, 224u);
    }
    ep_fill_rect(rgba_out, 195, 296, 210, 48, y_r, y_g, y_b, 255u);
    ep_draw_text_center(rgba_out, W / 2, 310, 196, P0_F20_CFM_BTN_CLOSE, 0u, 0u, 0u);
}

void p0_enroll_confirm_render_rgba(const P0EnrollSession *sess,
                                   const Z8FaceVault     *vault,
                                   const uint16_t        *extracted_rgb565,
                                   uint16_t               ext_w,
                                   uint16_t               ext_h,
                                   uint8_t               *rgba_out) {
    if (!sess) {
        if (rgba_out) memset(rgba_out, 0, P0_GRID_BYTES);
        return;
    }
    P0ConfirmView view;
    view.phase    = sess->phase;
    view.source   = sess->source;
    view.err_code = sess->err_code;
    view.plan     = sess->plan;
    p0_enroll_confirm_render_view_rgba(&view, vault,
                                       extracted_rgb565 ? extracted_rgb565 : sess->thumb_rgb565,
                                       ext_w, ext_h, rgba_out);
}
