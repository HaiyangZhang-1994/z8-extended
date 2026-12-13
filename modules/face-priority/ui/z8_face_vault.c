/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C 4.22 / r105 Zero-Fenestra Pure EL1)
 * Face Sample Thumbnail Vault (FACETHM.BIN), Rich Per-Sample Quality Metadata,
 * Pure-Integer NV12->RGB565 Portrait Cropper, Lock-Step Gallery Ops, and
 * Lossless 24-Bit BMP Encoder.
 *
 * Linked strictly in .face_vault (0x40A14000..0x40A20000).
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - 0 writable .data/.bss globals in ROM.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 ARMv8.2+, 0 LL/SC.
 */
#include "z8_face_vault.h"
#include "z8_ai_ui_abi.h"
#include <string.h>

#if defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_ENROLL_HOST_TEST)
Z8FaceVaultCtrl z8_face_vault_host_ctrl;
#endif

static inline int32_t fv_clamp(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint16_t fv_pack_rgb565(int32_t r, int32_t g, int32_t b) {
    uint32_t ur = (uint32_t)fv_clamp(r, 0, 255);
    uint32_t ug = (uint32_t)fv_clamp(g, 0, 255);
    uint32_t ub = (uint32_t)fv_clamp(b, 0, 255);
    return (uint16_t)(((ur >> 3u) << 11u) | ((ug >> 2u) << 5u) | (ub >> 3u));
}

/* Tableless IEEE 802.3 CRC32 (0 B .rodata, 0 LL/SC, pure scalar) */
uint32_t z8_face_vault_crc32(const uint8_t *buf, uint32_t len) {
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

void z8_face_vault_init(Z8FaceVault *v) {
    if (!v) return;
    memset(v, 0, sizeof(*v));
    v->hdr.magic       = Z8_FACE_VAULT_MAGIC;
    v->hdr.version     = Z8_FACE_VAULT_VERSION;
    v->hdr.total_bytes = (uint32_t)sizeof(Z8FaceVault);
    z8_face_vault_seal_crc(v);
}

void z8_face_vault_seal_crc(Z8FaceVault *v) {
    if (!v) return;
    v->hdr.magic       = Z8_FACE_VAULT_MAGIC;
    v->hdr.version     = Z8_FACE_VAULT_VERSION;
    v->hdr.total_bytes = (uint32_t)sizeof(Z8FaceVault);
    v->hdr.crc32       = z8_face_vault_crc32((const uint8_t *)v->entries,
                                             (uint32_t)sizeof(v->entries));
}

int z8_face_vault_verify_crc(const Z8FaceVault *v) {
    if (!v) return 0;
    if (v->hdr.magic != Z8_FACE_VAULT_MAGIC ||
        v->hdr.version != Z8_FACE_VAULT_VERSION ||
        v->hdr.total_bytes != (uint32_t)sizeof(Z8FaceVault)) {
        return 0;
    }
    uint32_t calc = z8_face_vault_crc32((const uint8_t *)v->entries,
                                        (uint32_t)sizeof(v->entries));
    return (calc == v->hdr.crc32) ? 1 : 0;
}

uint8_t z8_face_vault_eval_grade(const Z8FaceSampleMeta *m, uint32_t sample_slot) {
    if (!m || !m->valid) return Z8_FGRADE_WEAK;
    int has_modern = ((m->focus_flags & (Z8_FSF_HAS_FACENP | Z8_FSF_HAS_A1A)) != 0u) ? 1 : 0;
    int has_eye_or_lm = ((m->focus_flags & (Z8_FSF_HW_EYE_LOCK | Z8_FSF_LAND5_OK)) != 0u) ? 1 : 0;
    int occl_ok = ((m->focus_flags & Z8_FSF_OCCL_PASS) != 0u) ? 1 : 0;
    int is_side = (m->source == Z8_FSRC_LEFT || m->source == Z8_FSRC_RIGHT ||
                   m->yaw_deg <= -16 || m->yaw_deg >= 16) ? 1 : 0;
    int is_anchor = (sample_slot == 0u || m->anchor_sim_q15 >= 32000) ? 1 : 0;
    int32_t exc_thr  = is_side ? 13763 /* 0.42 Q15 */ : 15729 /* 0.48 Q15 */;
    int32_t good_thr = is_side ? 11141 /* 0.34 Q15 */ : 13763 /* 0.42 Q15 */;
    int sim_exc  = (is_anchor || m->anchor_sim_q15 >= exc_thr) ? 1 : 0;
    int sim_good = (is_anchor || m->anchor_sim_q15 >= good_thr) ? 1 : 0;

    if (has_modern && has_eye_or_lm && occl_ok && sim_exc &&
        m->sharpness >= 55u && m->face_px >= 40u) {
        return Z8_FGRADE_EXCELLENT;
    }
    if (has_modern && m->sharpness >= 28u && sim_good) {
        return Z8_FGRADE_GOOD;
    }
    return Z8_FGRADE_WEAK;
}

/* Pure-integer BT.601 NV12 ROI -> 64x64 RGB565 portrait thumbnail cropper.
 * Expands the tight face box by +30% margin (square-clamped inside ROI) so
 * forehead, eyes, chin & ears are framed cleanly like Sony/Canon face thumbnails. */
int z8_face_vault_pack_rgb565_from_nv12(
    const uint8_t *y_plane,
    const uint8_t *uv_plane,
    int32_t        roi_w,
    int32_t        roi_h,
    int32_t        face_x0,
    int32_t        face_y0,
    int32_t        face_x1,
    int32_t        face_y1,
    uint16_t       out_rgb565[Z8_FACE_THUMB_PIXELS]
) {
    if (!y_plane || !uv_plane || !out_rgb565 || roi_w < 8 || roi_h < 8) return 0;

    int32_t bw = face_x1 - face_x0;
    int32_t bh = face_y1 - face_y0;
    if (bw < 4 || bh < 4) {
        face_x0 = 0; face_y0 = 0;
        face_x1 = roi_w; face_y1 = roi_h;
        bw = roi_w; bh = roi_h;
    }

    int32_t side = (bw > bh) ? bw : bh;
    side = (side * 13 + 5) / 10; /* +30% portrait headroom */
    int32_t min_dim = (roi_w < roi_h) ? roi_w : roi_h;
    if (side > min_dim) side = min_dim;
    if (side < 4) side = 4;

    int32_t cx = (face_x0 + face_x1) >> 1;
    int32_t cy = (face_y0 + face_y1) >> 1;
    /* Slight upward shift (-4%) so hair/forehead isn't clipped */
    cy -= (side / 25);

    int32_t sx0 = cx - (side >> 1);
    int32_t sy0 = cy - (side >> 1);
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx0 + side > roi_w) sx0 = roi_w - side;
    if (sy0 + side > roi_h) sy0 = roi_h - side;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;

    /* Fixed-point Q16 sampling with 2x2 bilinear Y + nearest UV */
    int32_t step_q16 = (side << 16) / (int32_t)Z8_FACE_THUMB_W;
    int32_t uv_stride = roi_w;
    int32_t max_y = roi_h - 1;
    int32_t max_x = roi_w - 1;
    int32_t max_uv_row = (roi_h >> 1) - 1;
    if (max_uv_row < 0) max_uv_row = 0;

    for (uint32_t dy = 0u; dy < Z8_FACE_THUMB_H; ++dy) {
        int32_t fy_q16 = (sy0 << 16) + ((int32_t)dy * step_q16) + (step_q16 >> 1);
        int32_t iy0 = fv_clamp(fy_q16 >> 16, 0, max_y);
        int32_t iy1 = (iy0 < max_y) ? (iy0 + 1) : iy0;
        int32_t wy  = (fy_q16 >> 8) & 255;
        int32_t uvy = fv_clamp(iy0 >> 1, 0, max_uv_row);
        const uint8_t *y_row0 = y_plane + iy0 * roi_w;
        const uint8_t *y_row1 = y_plane + iy1 * roi_w;
        const uint8_t *uv_row = uv_plane + uvy * uv_stride;

        for (uint32_t dx = 0u; dx < Z8_FACE_THUMB_W; ++dx) {
            int32_t fx_q16 = (sx0 << 16) + ((int32_t)dx * step_q16) + (step_q16 >> 1);
            int32_t ix0 = fv_clamp(fx_q16 >> 16, 0, max_x);
            int32_t ix1 = (ix0 < max_x) ? (ix0 + 1) : ix0;
            int32_t wx  = (fx_q16 >> 8) & 255;

            int32_t y00 = (int32_t)y_row0[ix0];
            int32_t y01 = (int32_t)y_row0[ix1];
            int32_t y10 = (int32_t)y_row1[ix0];
            int32_t y11 = (int32_t)y_row1[ix1];
            int32_t yt  = y00 + (((y01 - y00) * wx) >> 8);
            int32_t yb  = y10 + (((y11 - y10) * wx) >> 8);
            int32_t yv  = yt + (((yb - yt) * wy) >> 8);

            int32_t uvx = (ix0 & ~1);
            if (uvx + 1 >= uv_stride) uvx = (uv_stride >= 2) ? (uv_stride - 2) : 0;
            int32_t u = (int32_t)uv_row[uvx] - 128;
            int32_t v = (int32_t)uv_row[uvx + 1] - 128;

            /* Full-range integer BT.601 YUV -> RGB */
            int32_t r = yv + ((359 * v + 128) >> 8);
            int32_t g = yv - ((88 * u + 183 * v + 128) >> 8);
            int32_t b = yv + ((454 * u + 128) >> 8);

            out_rgb565[dy * Z8_FACE_THUMB_W + dx] = fv_pack_rgb565(r, g, b);
        }
    }
    return 1;
}

int z8_face_vault_record_sample(
    Z8FaceVault            *v,
    uint32_t                person_slot,
    uint32_t                sample_slot,
    const Z8FaceSampleMeta *meta_in,
    const uint16_t          rgb565[Z8_FACE_THUMB_PIXELS]
) {
    if (!v || !meta_in || !rgb565) return 0;
    if (person_slot >= Z8_FACE_VAULT_PERSONS || sample_slot >= Z8_FACE_VAULT_SLOTS) return 0;
    if (v->hdr.magic != Z8_FACE_VAULT_MAGIC) z8_face_vault_init(v);

    Z8FaceSampleEntry *e = &v->entries[person_slot][sample_slot];
    Z8FaceSampleMeta m = *meta_in;
    m.valid = 1u;
    if (m.sharpness > 999u) m.sharpness = 999u;
    if (m.yaw_deg < -60) m.yaw_deg = -60;
    if (m.yaw_deg >  60) m.yaw_deg =  60;
    v->hdr.capture_seq++;
    m.capture_seq   = v->hdr.capture_seq;
    m.quality_grade = z8_face_vault_eval_grade(&m, sample_slot);
    e->meta = m;
    memcpy(e->rgb565, rgb565, sizeof(e->rgb565));

    v->hdr.seq++;
    z8_face_vault_seal_crc(v);

    volatile Z8FaceVaultCtrl *ctrl = z8_face_vault_ctrl();
    if (ctrl->magic == Z8_FACE_VAULT_CTRL_MAGIC) {
        uint64_t bit = UINT64_C(1) << (person_slot * Z8_FACE_VAULT_SLOTS + sample_slot);
        ctrl->bmp_dirty_mask |= bit;
        ctrl->last_cap_person = (uint8_t)person_slot;
        ctrl->last_cap_slot   = (uint8_t)sample_slot;
        ctrl->last_cap_valid  = 1u;
        __atomic_store_n(&ctrl->vault_dirty_gen, ctrl->vault_dirty_gen + 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&ctrl->insp_dirty_seq, ctrl->insp_dirty_seq + 1u, __ATOMIC_RELEASE);
    }
    return 1;
}

static void fv_swap_person_rows(Z8FaceVault *v, uint32_t a, uint32_t b) {
    uint32_t *pa = (uint32_t *)v->entries[a];
    uint32_t *pb = (uint32_t *)v->entries[b];
    uint32_t nw = (uint32_t)(sizeof(v->entries[0]) / 4u);
    for (uint32_t i = 0u; i < nw; ++i) {
        uint32_t t = pa[i];
        pa[i] = pb[i];
        pb[i] = t;
    }
}

int z8_face_vault_apply_op(Z8FaceVault *v, uint32_t op, uint32_t arg, uint64_t *dirty_bmp_mask) {
    if (!v || v->hdr.magic != Z8_FACE_VAULT_MAGIC) return 0;
    uint64_t dmask = 0ULL;

    if (op == Z8_GAL_OP_MOVE_UP) {
        if (arg == 0u || arg >= Z8_FACE_VAULT_PERSONS) return 0;
        fv_swap_person_rows(v, arg, arg - 1u);
        dmask |= (UINT64_C(0xFF) << ((arg - 1u) * 8u)) | (UINT64_C(0xFF) << (arg * 8u));
    } else if (op == Z8_GAL_OP_MOVE_DOWN) {
        if (arg + 1u >= Z8_FACE_VAULT_PERSONS) return 0;
        fv_swap_person_rows(v, arg, arg + 1u);
        dmask |= (UINT64_C(0xFF) << (arg * 8u)) | (UINT64_C(0xFF) << ((arg + 1u) * 8u));
    } else if (op == Z8_GAL_OP_PIN_TOP) {
        if (arg == 0u || arg >= Z8_FACE_VAULT_PERSONS) return 0;
        for (uint32_t i = arg; i > 0u; --i) {
            fv_swap_person_rows(v, i, i - 1u);
            dmask |= (UINT64_C(0xFF) << ((i - 1u) * 8u)) | (UINT64_C(0xFF) << (i * 8u));
        }
    } else if (op == Z8_GAL_OP_DELETE) {
        if (arg >= Z8_FACE_VAULT_PERSONS) return 0;
        for (uint32_t i = arg; i + 1u < Z8_FACE_VAULT_PERSONS; ++i) {
            memcpy(v->entries[i], v->entries[i + 1u], sizeof(v->entries[0]));
            dmask |= (UINT64_C(0xFF) << (i * 8u));
        }
        memset(v->entries[Z8_FACE_VAULT_PERSONS - 1u], 0, sizeof(v->entries[0]));
        dmask |= (UINT64_C(0xFF) << ((Z8_FACE_VAULT_PERSONS - 1u) * 8u));
    } else if (op == Z8_GAL_OP_RESET_ADAPTIVE) {
        if (arg >= Z8_FACE_VAULT_PERSONS) return 0;
        for (uint32_t s = Z8_FACE_VAULT_CORE_SLOTS; s < Z8_FACE_VAULT_SLOTS; ++s) {
            memset(&v->entries[arg][s], 0, sizeof(v->entries[0][0]));
            dmask |= (UINT64_C(1) << (arg * 8u + s));
        }
    } else if (op == Z8_GAL_OP_DEL_SAMPLE) {
        uint32_t pslot = (arg >> 4u) & 0xFu;
        uint32_t sslot = arg & 0xFu;
        if (pslot >= Z8_FACE_VAULT_PERSONS || sslot >= Z8_FACE_VAULT_SLOTS) return 0;
        /* Exact 1-to-1 slot clear matching pose_tags & 3u in both core [0..3] and adaptive [4..7] */
        memset(&v->entries[pslot][sslot], 0, sizeof(v->entries[0][0]));
        dmask |= (UINT64_C(1) << (pslot * 8u + sslot));
    } else {
        return 0;
    }

    v->hdr.seq++;
    z8_face_vault_seal_crc(v);
    if (dirty_bmp_mask) *dirty_bmp_mask |= dmask;
    return 1;
}

static inline void bmp_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static inline void bmp_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

uint32_t z8_face_vault_encode_bmp24(const uint16_t rgb565[Z8_FACE_THUMB_PIXELS],
                                    uint8_t *out_bmp_12342) {
    if (!rgb565 || !out_bmp_12342) return 0u;
    const uint32_t W = Z8_FACE_THUMB_W;
    const uint32_t H = Z8_FACE_THUMB_H;
    const uint32_t img_bytes = W * H * 3u;
    const uint32_t file_bytes = 54u + img_bytes;

    memset(out_bmp_12342, 0, 54u);
    /* BITMAPFILEHEADER (14 B) */
    out_bmp_12342[0] = 'B';
    out_bmp_12342[1] = 'M';
    bmp_put32(out_bmp_12342 + 2u, file_bytes);
    bmp_put32(out_bmp_12342 + 10u, 54u);
    /* BITMAPINFOHEADER (40 B) */
    bmp_put32(out_bmp_12342 + 14u, 40u);
    bmp_put32(out_bmp_12342 + 18u, W);
    bmp_put32(out_bmp_12342 + 22u, H); /* positive = standard bottom-up */
    bmp_put16(out_bmp_12342 + 26u, 1u);
    bmp_put16(out_bmp_12342 + 28u, 24u);
    bmp_put32(out_bmp_12342 + 34u, img_bytes);

    uint8_t *dst = out_bmp_12342 + 54u;
    for (uint32_t y = 0u; y < H; ++y) {
        const uint16_t *src_row = rgb565 + (H - 1u - y) * W;
        for (uint32_t x = 0u; x < W; ++x) {
            uint16_t px = src_row[x];
            uint32_t r5 = (px >> 11u) & 31u;
            uint32_t g6 = (px >> 5u)  & 63u;
            uint32_t b5 = px & 31u;
            *dst++ = (uint8_t)((b5 << 3u) | (b5 >> 2u)); /* B */
            *dst++ = (uint8_t)((g6 << 2u) | (g6 >> 4u)); /* G */
            *dst++ = (uint8_t)((r5 << 3u) | (r5 >> 2u)); /* R */
        }
    }
    return file_bytes;
}

void z8_face_vault_bmp_relpath(uint32_t person_slot, uint32_t sample_slot, char out[32]) {
    static const char k_suffix[Z8_FACE_VAULT_SLOTS][12] = {
        "0_FRONT.BMP", "1_LEFT.BMP",  "2_RIGHT.BMP", "3_EXTRA.BMP",
        "4_AUTO1.BMP", "5_AUTO2.BMP", "6_AUTO3.BMP", "7_AUTO4.BMP"
    };
    if (!out) return;
    if (person_slot >= Z8_FACE_VAULT_PERSONS) person_slot = 0u;
    if (sample_slot >= Z8_FACE_VAULT_SLOTS)   sample_slot = 0u;
    const char *pfx = "FACES\\P";
    uint32_t at = 0u;
    while (*pfx && at < 28u) out[at++] = *pfx++;
    out[at++] = (char)('1' + person_slot);
    out[at++] = '_';
    const char *sfx = k_suffix[sample_slot];
    while (*sfx && at < 31u) out[at++] = *sfx++;
    out[at] = '\0';
}

/* ============================================================================
 * 5. Cross-CPU Control Block & On-Demand Heap Lifecycle (0 LL/SC!)
 * ============================================================================ */

Z8FaceVaultCtrl *z8_face_vault_ctrl_ensure_init(void) {
    volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_FACE_VAULT_CTRL_MAGIC &&
        c->version == Z8_FACE_VAULT_CTRL_VER) {
        return (Z8FaceVaultCtrl *)(uintptr_t)c;
    }
    Z8FaceVaultCtrl *p = (Z8FaceVaultCtrl *)(uintptr_t)c;
    memset(p, 0, sizeof(*p));
    p->version = Z8_FACE_VAULT_CTRL_VER;
    __atomic_store_n(&c->magic, Z8_FACE_VAULT_CTRL_MAGIC, __ATOMIC_RELEASE);
    return p;
}

void z8_face_vault_reset_dormant(void) {
    volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_FACE_VAULT_CTRL_MAGIC) {
        __atomic_store_n(&c->insp_active, 0u, __ATOMIC_RELEASE);
        z8_face_insp_release_heap_buf();
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
        uint64_t raw = __atomic_load_n(&c->vault_raw_va, __ATOMIC_ACQUIRE);
        if (raw != 0ULL) {
            __atomic_store_n(&c->vault_ptr_va, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&c->vault_raw_va, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&c->vault_loaded, 0u, __ATOMIC_RELEASE);
            ((void (*)(void *))(uintptr_t)UINT64_C(0x40D2C448))((void *)(uintptr_t)raw);
        }
#endif
    }
    Z8FaceVaultCtrl *p = (Z8FaceVaultCtrl *)(uintptr_t)c;
    memset(p, 0, sizeof(*p));
}

Z8FaceVault *z8_face_vault_get(int alloc_if_missing) {
    Z8FaceVaultCtrl *c = z8_face_vault_ctrl_ensure_init();
    uint64_t va = __atomic_load_n(&c->vault_ptr_va, __ATOMIC_ACQUIRE);
    if (va != 0ULL) {
        return (Z8FaceVault *)(uintptr_t)va;
    }
    if (!alloc_if_missing) return (Z8FaceVault *)0;
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
    void *raw = ((void *(*)(uint32_t, uint32_t))(uintptr_t)UINT64_C(0x40D2C408))(
        (uint32_t)(sizeof(Z8FaceVault) + 64u), 0u
    );
    if (!raw) return (Z8FaceVault *)0;
    uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
    Z8FaceVault *v = (Z8FaceVault *)aligned;
    z8_face_vault_init(v);
    c->vault_raw_va = (uint64_t)(uintptr_t)raw;
    __atomic_store_n(&c->vault_ptr_va, (uint64_t)aligned, __ATOMIC_RELEASE);
    __atomic_store_n(&c->vault_loaded, 1u, __ATOMIC_RELEASE);
    return v;
#else
    return (Z8FaceVault *)0;
#endif
}
