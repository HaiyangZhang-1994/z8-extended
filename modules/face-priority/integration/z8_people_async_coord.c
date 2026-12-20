/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15) Unified People-Mode Runtime Coordinator.
 * Lives exclusively in Bank #33 .face_hd_rt (0x40B0B000..0x40B0D000, 8 KiB).
 * Strictly pure scalar C11 (-Oz -mgeneral-regs-only -mstrict-align, 0 FP/SIMD/LL-SC/.data/.bss/libc).
 */
#include "z8_people_async_coord.h"
#include "z8_async_af_telem.h"
#include "z8_bird_c2_hybrid.h"
#include "z8_m1_u384_arm64.h"
#include "z8_subject_select_abi.h"
#include "z8_af_b1_abi.h"
#include "z8_xm6_reid_abi.h"
#include "z8_p0_mbox_abi.h"
#include "z8_face_c2_zoom.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST)
#define FHB_SEC(nm) __attribute__((section(".face_c2_zoom.text." #nm), noinline))
#else
#define FHB_SEC(nm)
#endif

#ifndef Z8_BODYNP_HOST_TEST
extern int32_t  m1_rom_open(const char *path, uint32_t flags, uint32_t attr);
extern uint32_t m1_rom_close(int32_t fd);
extern uint32_t m1_rom_read(int32_t fd, void *dst, uint32_t n, uint32_t *got);
extern int      m1_rom_civac(void *addr, uint32_t bytes);
extern int      z8_fp_bird_snapshot_l0(
    uint32_t *out_seq, uint32_t *out_w, uint32_t *out_h,
    uint32_t *out_cv_fid, int32_t *out_cv_w, int32_t *out_cv_h
);
extern int      z8_fp_bird_copy_strip_nv12_hd(
    uint32_t  expect_tap_seq,
    int32_t   src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
    uint32_t  dst_w,  uint32_t dst_h,
    int32_t   strip_y0, int32_t strip_h,
    uint8_t  *out_y,  uint8_t *out_uv,
    uint32_t *out_hold_us
);
extern uint8_t *z8_fp_bird_get_strip_scratch(void);

#define FHB_ROM_WS_TO_CPU ((uintptr_t (*)(uintptr_t))(uintptr_t)UINT64_C(0x41186718))
#endif

static FHB_SEC(fhb_zero) void fhb_zero(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) p[i] = 0u;
}

static FHB_SEC(fhb_copy) void fhb_copy(void *dst, const void *src, uint32_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t    *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; ++i) d[i] = s[i];
}

static inline int32_t fhb_clamp32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline uint16_t fhb_u16(uint32_t v) {
    return (v > 65535u) ? 65535u : (uint16_t)v;
}

static FHB_SEC(fhb_now_us) uint64_t fhb_now_us(void) {
#if defined(__aarch64__) && !defined(Z8_BODYNP_HOST_TEST)
    uint64_t cnt = 0u, frq = 0u;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0" : "=r"(cnt), "=r"(frq));
    uint32_t f = (uint32_t)frq;
    if (f == 0u) f = 24000000u;
    return (cnt / (uint64_t)f) * UINT64_C(1000000) + ((cnt % (uint64_t)f) * UINT64_C(1000000)) / (uint64_t)f;
#else
    return 0u;
#endif
}

static FHB_SEC(fhb_civac) void fhb_civac(void *addr, uint32_t bytes) {
#ifndef Z8_BODYNP_HOST_TEST
    if (!addr || !bytes) return;
    uintptr_t s = (uintptr_t)addr & ~(uintptr_t)63u;
    uintptr_t e = ((uintptr_t)addr + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uint8_t *cur = (uint8_t *)s;
    uintptr_t rem = e - s;
    while (rem > 0u) {
        uint32_t n = (rem > 0x80000u) ? 0x80000u : (uint32_t)rem;
        (void)m1_rom_civac(cur, n);
        cur += n; rem -= n;
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)addr; (void)bytes;
#endif
}

static FHB_SEC(fhb_state_get) volatile z8_fhb1_state_t *fhb_state_get(void) {
#ifndef Z8_BODYNP_HOST_TEST
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) {
        return (volatile z8_fhb1_state_t *)0;
    }
    volatile z8_fhb1_state_t *s = (volatile z8_fhb1_state_t *)(uintptr_t)Z8_FHB1_STATE_VA;
    if (s->magic != Z8_FHB1_MAGIC || s->version != Z8_FHB1_VERSION) {
        fhb_zero((void *)(uintptr_t)s, (uint32_t)sizeof(z8_fhb1_state_t));
        s->version = Z8_FHB1_VERSION;
        s->magic   = Z8_FHB1_MAGIC;
    }
    return s;
#else
    return (volatile z8_fhb1_state_t *)0;
#endif
}

static FHB_SEC(fhb_fc2z_get) z8_fc2z_state_t *fhb_fc2z_get(void) {
#ifndef Z8_BODYNP_HOST_TEST
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) {
        return (z8_fc2z_state_t *)0;
    }
    z8_fc2z_state_t *fc = (z8_fc2z_state_t *)(uintptr_t)Z8_FC2Z_STATE_VA;
    if (fc->magic != Z8_FC2Z_MAGIC || fc->version != Z8_FC2Z_VERSION) {
        z8_fc2z_init(fc, 1u);
    }
    return fc;
#else
    return (z8_fc2z_state_t *)0;
#endif
}

static FHB_SEC(fhb_p0bd_get) z8_p0_body_mbox_t *fhb_p0bd_get(void) {
#ifndef Z8_BODYNP_HOST_TEST
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) {
        return (z8_p0_body_mbox_t *)0;
    }
    z8_p0_body_mbox_t *mb = (z8_p0_body_mbox_t *)(uintptr_t)Z8_P0_BODY_MBOX_VA;
    if (mb->cfg.magic != Z8_P0_BODY_MBOX_MAGIC || mb->cfg.abi_ver != Z8_P0_BODY_MBOX_ABI_VER) {
        z8_body_mbox_init_defaults(mb);
    }
    return mb;
#else
    return (z8_p0_body_mbox_t *)0;
#endif
}

FHB_SEC(z8_fhb1_reset_on_arm) void z8_fhb1_reset_on_arm(void) {
    volatile z8_fhb1_state_t *s = fhb_state_get();
    if (s) {
        uint32_t prev_runs = s->facenp_any_runs;
        uint32_t prev_last = s->last_facenp_any_us;
        fhb_zero((void *)(uintptr_t)s, (uint32_t)sizeof(z8_fhb1_state_t));
        s->version = Z8_FHB1_VERSION;
        s->magic   = Z8_FHB1_MAGIC;
        s->facenp_any_runs    = prev_runs;
        s->last_facenp_any_us = prev_last;
    }
    z8_fc2z_state_t *fc = fhb_fc2z_get();
    if (fc) {
        z8_fc2z_init(fc, 1u);
        fc->enabled      = 1u;
        fc->bundle_ready = 1u;
    }
}

FHB_SEC(z8_fhb1_on_disarm_req) void z8_fhb1_on_disarm_req(void) {
    z8_fc2z_state_t *fc = fhb_fc2z_get();
    if (fc) {
        fc->enabled = 0u;
        fc->active  = 0u;
        fc->mbox.active = 0u;
    }
}

FHB_SEC(z8_fhb1_on_tick_begin) void z8_fhb1_on_tick_begin(void) {
    volatile z8_fhb1_state_t *s = fhb_state_get();
    if (!s) return;
    s->tick_t0_us       = fhb_now_us();
    s->cur_land5_us     = 0u;
    s->cur_facenp_us    = 0u;
    s->cur_a1a_us       = 0u;
    s->cur_face_tick_us = 0u;
    s->cur_flags        = 0u;
}

FHB_SEC(z8_fhb1_on_land5_done) void z8_fhb1_on_land5_done(uint32_t dt_us, int ok) {
    volatile z8_fhb1_state_t *s = fhb_state_get();
    if (!s) return;
    s->cur_land5_us += dt_us;
    if (ok) s->cur_flags |= Z8_FHB1_FL_LAND5_OK;
}

FHB_SEC(z8_fhb1_on_facenp_done) void z8_fhb1_on_facenp_done(uint32_t dt_us, int ok) {
    volatile z8_fhb1_state_t *s = fhb_state_get();
    if (!s) return;
    s->cur_facenp_us += dt_us;
    if (ok) {
        s->cur_flags |= Z8_FHB1_FL_FACENP_OK;
        uint32_t idx = s->facenp_any_runs;
        s->last_facenp_any_us = dt_us;
        s->facenp_any_ring[idx % 6u] = dt_us;
        s->facenp_any_runs = idx + 1u;
    }
}

FHB_SEC(z8_fhb1_on_a1a_done) void z8_fhb1_on_a1a_done(uint32_t dt_us, int ok) {
    volatile z8_fhb1_state_t *s = fhb_state_get();
    if (!s) return;
    s->cur_a1a_us += dt_us;
    if (ok) s->cur_flags |= Z8_FHB1_FL_A1A_OK;
}

FHB_SEC(z8_fhb1_on_face_tick_done) void z8_fhb1_on_face_tick_done(uint32_t dt_us) {
    volatile z8_fhb1_state_t *s = fhb_state_get();
    if (!s) return;
    s->cur_face_tick_us = dt_us;
}

#ifndef Z8_BODYNP_HOST_TEST
/* Load A/B:\FWEXT\BODYNP.BIN or BODYMDL.BIN once into Slot 3 +0x031000..+0x04FFFF (124 KiB spare).
 * Automatically retries once if a new file is pushed via USB 0x95E4 (HIL1 file_gen bump)! */
static FHB_SEC(fhb_ensure_body_model) int fhb_ensure_body_model(volatile z8_fhb1_state_t *s) {
    if (s->body_model_ready) return 1;
    uint32_t fgen = z8_c2_req_reload_epoch((char *)0, (char *)0, 0u);
    if (s->body_model_err != 0) {
        if (fgen == s->last_hil_fgen_seen) return 0;
        s->body_model_err = 0;
    }
    s->last_hil_fgen_seen = fgen;

    uint64_t pool_base = *(const volatile uint64_t *)(uintptr_t)Z8_M1_DSP_POOL_PTR_VA;
    if (pool_base < UINT64_C(0x0A00000000) || pool_base >= UINT64_C(0x0A80000000)) {
        s->body_model_err = -101;
        return 0;
    }
    uint64_t dst_va = pool_base + (uint64_t)Z8_XM6_CORE2_UNUSED_QDATA_OFFSET + (uint64_t)Z8_FHB1_BODY_SLOT3_OFF;
    s->body_slot3_va_lo = (uint32_t)(dst_va & 0xFFFFFFFFu);

    int32_t fd = m1_rom_open("A:\\FWEXT\\BODYNP.BIN", 0u, 0x20u);
    if ((uint32_t)fd == 0x7FFF0000u || fd < 0) fd = m1_rom_open("A:\\FWEXT\\BODYMDL.BIN", 0u, 0x20u);
    if ((uint32_t)fd == 0x7FFF0000u || fd < 0) fd = m1_rom_open("B:\\FWEXT\\BODYNP.BIN", 0u, 0x20u);
    if ((uint32_t)fd == 0x7FFF0000u || fd < 0) fd = m1_rom_open("B:\\FWEXT\\BODYMDL.BIN", 0u, 0x20u);
    if ((uint32_t)fd == 0x7FFF0000u || fd < 0) {
        s->body_model_err = -102;
        return 0;
    }

    uint8_t *dst = (uint8_t *)(uintptr_t)dst_va;
    uint32_t total = 0u;
    while (total < Z8_FHB1_BODY_SLOT3_MAX) {
        uint32_t chunk = Z8_FHB1_BODY_SLOT3_MAX - total;
        if (chunk > 16384u) chunk = 16384u;
        uint32_t got = 0u;
        fhb_civac(dst + total, chunk);
        uint32_t rrc = m1_rom_read(fd, dst + total, chunk, &got);
        fhb_civac(dst + total, chunk);
        if (rrc != 0u) {
            (void)m1_rom_close(fd);
            s->body_model_err = -103;
            return 0;
        }
        if (got == 0u) break;
        total += got;
    }
    (void)m1_rom_close(fd);
    if (total < 64u || total > Z8_FHB1_BODY_SLOT3_MAX) {
        s->body_model_err = -104;
        return 0;
    }

    uintptr_t cva = FHB_ROM_WS_TO_CPU((uintptr_t)dst_va);
    if (!((cva >= UINT64_C(0x0A00000000) && cva < UINT64_C(0x0A80000000)) ||
          (cva >= UINT64_C(0x0E00000000) && cva < UINT64_C(0x0E80000000)))) {
        cva = (uintptr_t)dst_va;
    }
    s->body_cached_va_lo = (uint32_t)(cva & 0xFFFFFFFFu);
    fhb_civac((void *)cva, total);

    z8_bodynp_model_view_t local_view;
    int brc = z8_bodynp_validate_and_bind((const void *)cva, (size_t)total, &local_view);
    if (brc != Z8_BODYNP_OK) {
        s->body_model_err = brc;
        return 0;
    }
    fhb_copy((void *)(uintptr_t)&s->body_cache.view, &local_view, (uint32_t)sizeof(local_view));
    s->body_model_bytes = total;
    s->body_model_crc32 = local_view.crc32;
    s->body_model_err   = 0;
    s->body_model_ready = 1u;
    return 1;
}

static inline int8_t fhb_u8_to_body_i8(int32_t c) {
    c = fhb_clamp32(c, 0, 255);
    int32_t num = (2 * c - 255) * 127;
    int32_t q = (num >= 0) ? ((num + 127) / 255) : -((-num + 127) / 255);
    return (int8_t)fhb_clamp32(q, -127, 127);
}

static FHB_SEC(fhb_get_subject_db) const z8_subject_db_t *fhb_get_subject_db(void) {
    uint64_t db_raw = *(const volatile uint64_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    if (db_raw >= UINT64_C(0x0E00000000) && db_raw < UINT64_C(0x0E80000000)) {
        db_raw -= UINT64_C(0x400000000);
    }
    if (db_raw < UINT64_C(0x0A00000000) || db_raw >= UINT64_C(0x0A80000000)) {
        return (const z8_subject_db_t *)0;
    }
    return (const z8_subject_db_t *)(uintptr_t)db_raw;
}

typedef struct fhb_body_cand {
    int32_t  gid;
    uint16_t gen16;
    uint16_t lv_h;
    int16_t  cv_cx, cv_cy, cv_w, cv_h;
    int32_t  x0, y0, w, h;
    uint32_t rank;
} fhb_body_cand_t;

static inline uint8_t fhb_read_camera_rot_mode(void) {
#if defined(__aarch64__) && !defined(Z8_BODYNP_HOST_TEST)
    uint32_t pose = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A032B7B40);
    if (pose == 1u) return 2u; /* EXIF 8 -> CCW90 to upright */
    if (pose == 2u) return 1u; /* EXIF 6 -> CW90 to upright */
#endif
    return 0u;
}

static FHB_SEC(fhb_collect_body_cands) uint32_t fhb_collect_body_cands(
    const z8_subject_db_t *db,
    uint32_t               l0_w,
    uint32_t               l0_h,
    int32_t                cv_w,
    int32_t                cv_h,
    int32_t                vip_gid,
    uint8_t                rot_mode,
    fhb_body_cand_t        out[Z8_P0_BODY_MBOX_MAX_CANDS]
) {
    if (!db || cv_w <= 0 || cv_h <= 0) return 0u;
    uint32_t n = 0u;
    int portrait = (rot_mode == 1u || rot_mode == 2u) ? 1 : 0;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) continue;
        int has = 0;
        z8_rect16_t r = { 0, 0, 0, 0 };
        int8_t bslot = grp->part_slot[Z8_CAT_BODY_IND];
        if (bslot >= 0 && bslot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
            const z8_subject_part_t *p = &db->banks[Z8_CAT_BODY_IND].parts[(uint32_t)bslot];
            if (p->state == Z8_SUBJ_STATE_ACTIVE && p->expired_flag == 0u) {
                r = z8_part_get_rect(p);
                if (portrait ? (r.w >= 12 && r.h >= 6) : (r.w >= 6 && r.h >= 12)) has = 1;
            }
        }
        if (!has) {
            int8_t fslot = grp->part_slot[Z8_CAT_FACE_IND];
            if (fslot >= 0 && fslot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                const z8_subject_part_t *p = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)fslot];
                if (p->state == Z8_SUBJ_STATE_ACTIVE && p->expired_flag == 0u) {
                    z8_rect16_t fr = z8_part_get_rect(p);
                    if (fr.w >= 6 && fr.h >= 6) {
                        if (rot_mode == 1u) {
                            /* CW90 to upright (gs=2): torso lies toward +X */
                            r.x = (int16_t)(fr.x + (fr.w * 3) / 2);
                            r.y = fr.y;
                            r.w = (int16_t)(fr.w * 5);
                            r.h = (int16_t)((fr.h * 5) / 2);
                        } else if (rot_mode == 2u) {
                            /* CCW90 to upright (gs=1): torso lies toward -X */
                            r.x = (int16_t)(fr.x - (fr.w * 3) / 2);
                            r.y = fr.y;
                            r.w = (int16_t)(fr.w * 5);
                            r.h = (int16_t)((fr.h * 5) / 2);
                        } else {
                            r.x = fr.x;
                            r.y = (int16_t)(fr.y + (fr.h * 3) / 2);
                            r.w = (int16_t)((fr.w * 5) / 2);
                            r.h = (int16_t)(fr.h * 5);
                        }
                        has = 1;
                    }
                }
            }
        }
        if (!has) continue;
        int32_t cx = ((int32_t)r.x * (int32_t)l0_w) / cv_w;
        int32_t cy = ((int32_t)r.y * (int32_t)l0_h) / cv_h;
        int32_t raw_bw = ((int32_t)r.w * (int32_t)l0_w) / cv_w;
        int32_t raw_bh = ((int32_t)r.h * (int32_t)l0_h) / cv_h;
        int32_t bw = fhb_clamp32(raw_bw, portrait ? 64 : 48, (int32_t)l0_w - 4);
        int32_t bh = fhb_clamp32(raw_bh, portrait ? 48 : 64, (int32_t)l0_h - 4);
        int32_t x0 = fhb_clamp32(cx - (bw >> 1), 0, (int32_t)l0_w - bw);
        int32_t y0 = fhb_clamp32(cy - (bh >> 1), 0, (int32_t)l0_h - bh);
        uint32_t prio = grp->selection_rank + ((grp->group_id == vip_gid) ? 100000u : 0u);
        uint32_t slot = n;
        if (n < Z8_P0_BODY_MBOX_MAX_CANDS) {
            n++;
        } else {
            uint32_t min_i = 0u;
            for (uint32_t k = 1u; k < Z8_P0_BODY_MBOX_MAX_CANDS; ++k) {
                if (out[k].rank < out[min_i].rank) min_i = k;
            }
            if (prio <= out[min_i].rank) continue;
            slot = min_i;
        }
        out[slot].gid   = grp->group_id;
        out[slot].gen16 = (uint16_t)(grp->generation_id & 0xFFFFu);
        out[slot].lv_h  = (uint16_t)fhb_clamp32(portrait ? raw_bw : raw_bh, 1, 4095);
        out[slot].cv_cx = (int16_t)fhb_clamp32(((int32_t)r.x * 384) / cv_w, 0, 383);
        out[slot].cv_cy = (int16_t)fhb_clamp32(((int32_t)r.y * 256) / cv_h, 0, 255);
        out[slot].cv_w  = (int16_t)fhb_clamp32(((int32_t)r.w * 384) / cv_w, 4, 384);
        out[slot].cv_h  = (int16_t)fhb_clamp32(((int32_t)r.h * 256) / cv_h, 4, 256);
        out[slot].x0 = x0; out[slot].y0 = y0; out[slot].w = bw; out[slot].h = bh;
        out[slot].rank = prio;
    }
    return n;
}

static FHB_SEC(fhb_run_one_body_crop_and_infer) int fhb_run_one_body_crop_and_infer(
    volatile z8_fhb1_state_t      *s,
    const z8_bodynp_model_view_t  *mview,
    uint8_t                       *ws,
    uint32_t                       tap_seq,
    int32_t                        bx0,
    int32_t                        by0,
    int32_t                        bw,
    int32_t                        bh_px,
    uint8_t                        rot_mode,
    int8_t                         out_emb_q7[Z8_BODYNP_EMB_DIM],
    uint8_t                        out_sig20[Z8_P0_BODY_CLOTH_SIG_BYTES],
    uint32_t                      *out_crop_us,
    uint32_t                      *out_inf_us,
    uint32_t                      *out_hist_us,
    uint32_t                      *out_hold_us
) {
    int8_t *in_rgb0 = (int8_t *)ws;
    int8_t *scratch = (int8_t *)(ws + Z8_BODYNP_INPUT_BYTES);
    uint8_t y_strip[96u * 4u];
    uint8_t uv_strip[96u * 2u];
    uint32_t hold_max = 0u;
    int crop_ok = 0;
    int portrait = (rot_mode == 1u || rot_mode == 2u) ? 1 : 0;
    uint32_t copy_w = portrait ? 96u : 48u;
    uint32_t copy_h = portrait ? 48u : 96u;
    uint64_t tc0 = fhb_now_us();
    for (int attempt = 0; attempt < 2 && !crop_ok; ++attempt) {
        if (attempt > 0) {
            uint32_t lw = 0u, lh = 0u, cfid = 0u; int32_t cw = 0, ch = 0;
            if (!z8_fp_bird_snapshot_l0(&tap_seq, &lw, &lh, &cfid, &cw, &ch)) break;
        }
        crop_ok = 1;
        for (uint32_t sy = 0u; sy < copy_h; sy += 4u) {
            uint32_t shold = 0u;
            if (!z8_fp_bird_copy_strip_nv12_hd(tap_seq, bx0, by0, bw, bh_px, copy_w, copy_h,
                                               (int32_t)sy, 4, y_strip, uv_strip, &shold)) {
                crop_ok = 0;
                break;
            }
            if (shold > hold_max) hold_max = shold;
            for (uint32_t y = 0u; y < 4u; ++y) {
                const uint8_t *yr  = y_strip  + y * copy_w;
                const uint8_t *uvr = uv_strip + (y >> 1) * copy_w;
                uint32_t y_abs = sy + y;
                for (uint32_t x = 0u; x < copy_w; x += 2u) {
                    int32_t u = (int32_t)uvr[x] - 128, v = (int32_t)uvr[x + 1u] - 128;
                    int32_t rv = (359 * v) >> 8, guv = (-88 * u - 183 * v) >> 8, bu = (454 * u) >> 8;
                    int32_t y0 = (int32_t)yr[x], y1 = (int32_t)yr[x + 1u];
                    int8_t r0 = fhb_u8_to_body_i8(y0 + rv);
                    int8_t g0 = fhb_u8_to_body_i8(y0 + guv);
                    int8_t b0 = fhb_u8_to_body_i8(y0 + bu);
                    int8_t r1 = fhb_u8_to_body_i8(y1 + rv);
                    int8_t g1 = fhb_u8_to_body_i8(y1 + guv);
                    int8_t b1 = fhb_u8_to_body_i8(y1 + bu);
                    if (rot_mode == 1u) {
                        /* CW90 to upright 48x96: (x, y_abs) -> (47 - y_abs, x) */
                        uint32_t dx = 47u - y_abs;
                        int8_t *p0 = in_rgb0 + (x * 48u + dx) * 4u;
                        int8_t *p1 = in_rgb0 + ((x + 1u) * 48u + dx) * 4u;
                        p0[0] = r0; p0[1] = g0; p0[2] = b0; p0[3] = 0;
                        p1[0] = r1; p1[1] = g1; p1[2] = b1; p1[3] = 0;
                    } else if (rot_mode == 2u) {
                        /* CCW90 to upright 48x96: (x, y_abs) -> (y_abs, 95 - x) */
                        uint32_t dx = y_abs;
                        int8_t *p0 = in_rgb0 + ((95u - x) * 48u + dx) * 4u;
                        int8_t *p1 = in_rgb0 + ((94u - x) * 48u + dx) * 4u;
                        p0[0] = r0; p0[1] = g0; p0[2] = b0; p0[3] = 0;
                        p1[0] = r1; p1[1] = g1; p1[2] = b1; p1[3] = 0;
                    } else {
                        int8_t *dst_row = in_rgb0 + (y_abs * 48u) * 4u;
                        dst_row[x * 4u + 0u] = r0;
                        dst_row[x * 4u + 1u] = g0;
                        dst_row[x * 4u + 2u] = b0;
                        dst_row[x * 4u + 3u] = 0;
                        dst_row[(x + 1u) * 4u + 0u] = r1;
                        dst_row[(x + 1u) * 4u + 1u] = g1;
                        dst_row[(x + 1u) * 4u + 2u] = b1;
                        dst_row[(x + 1u) * 4u + 3u] = 0;
                    }
                }
            }
        }
    }
    *out_crop_us = (uint32_t)(fhb_now_us() - tc0);
    *out_hold_us = hold_max;
    if (!crop_ok) return 0;

    uint64_t ti0 = fhb_now_us();
    int brc = z8_bodynp_infer_neon(mview, in_rgb0, scratch, Z8_BODYNP_SCRATCH_BYTES, out_emb_q7);
    *out_inf_us = (uint32_t)(fhb_now_us() - ti0);
    if (brc != Z8_BODYNP_OK) {
        s->body_errors++;
        return 0;
    }
    s->body_runs++;

    z8_bodynp_cloth_hist_t *hist = (z8_bodynp_cloth_hist_t *)(void *)scratch;
    uint64_t th0 = fhb_now_us();
    z8_bodynp_cloth_hist_from_rgb0_i8(in_rgb0, 48, 96, 1, hist);
    *out_hist_us = (uint32_t)(fhb_now_us() - th0);
    fhb_copy(out_sig20, hist->sig20, Z8_P0_BODY_CLOTH_SIG_BYTES);
    return 1;
}

/* Probe up to max_probe active human torsos and publish live results into P0BD @ 0x0A11722900 */
static FHB_SEC(fhb_probe_bodies_impl) int fhb_probe_bodies_impl(
    volatile z8_fhb1_state_t *s,
    const z8_subject_db_t    *db,
    int32_t                   vip_gid,
    uint32_t                  max_probe,
    uint32_t                 *out_crop_us,
    uint32_t                 *out_inf_us,
    uint32_t                 *out_hist_us,
    uint32_t                 *out_hold_us
) {
    *out_crop_us = 0u; *out_inf_us = 0u; *out_hist_us = 0u; *out_hold_us = 0u;
    if (!fhb_ensure_body_model(s)) return 0;
    uint8_t *ws = z8_fp_bird_get_strip_scratch();
    uint32_t tap_seq = 0u, l0_w = 0u, l0_h = 0u, cv_fid = 0u;
    int32_t cv_w = 384, cv_h = 256;
    if (!ws || !z8_fp_bird_snapshot_l0(&tap_seq, &l0_w, &l0_h, &cv_fid, &cv_w, &cv_h) ||
        l0_w < 384u || l0_h < 256u) {
        return 0;
    }
    if (!db) db = fhb_get_subject_db();

    uint8_t rot_mode = fhb_read_camera_rot_mode();
    fhb_body_cand_t cands[Z8_P0_BODY_MBOX_MAX_CANDS];
    fhb_zero(cands, (uint32_t)sizeof(cands));
    uint32_t nc = fhb_collect_body_cands(db, l0_w, l0_h, cv_w, cv_h, vip_gid, rot_mode, cands);
    int from_db = (nc > 0u) ? 1 : 0;
    if (nc == 0u) {
        /* Fallback centered torso bench box if SubjectDb currently has 0 humans */
        cands[0].gid = -1; cands[0].gen16 = 0u; cands[0].lv_h = (uint16_t)(l0_h >> 1);
        cands[0].cv_cx = 192; cands[0].cv_cy = 128; cands[0].cv_w = 96; cands[0].cv_h = 128;
        cands[0].x0 = (int32_t)(l0_w >> 2); cands[0].y0 = (int32_t)(l0_h >> 2);
        cands[0].w  = (int32_t)(l0_w >> 2); cands[0].h  = (int32_t)(l0_h >> 1);
        nc = 1u;
    }
    if (nc > max_probe) nc = max_probe;

    z8_bodynp_model_view_t mview;
    fhb_copy(&mview, (const void *)(uintptr_t)&s->body_cache.view, (uint32_t)sizeof(mview));

    z8_body_mbox_resp_hdr_t rh;
    z8_body_mbox_resp_vec_t rv;
    fhb_zero(&rh, (uint32_t)sizeof(rh));
    fhb_zero(&rv, (uint32_t)sizeof(rv));
    rh.frame_id    = db ? db->frame_id : cv_fid;
    rh.model_state = Z8_BODY_MODEL_STATE_READY;

    uint32_t ok_cnt = 0u;
    for (uint32_t i = 0u; i < nc; ++i) {
        uint32_t cus = 0u, ius = 0u, hus = 0u, hdus = 0u;
        if (!fhb_run_one_body_crop_and_infer(
                s, &mview, ws, tap_seq, cands[i].x0, cands[i].y0, cands[i].w, cands[i].h, rot_mode,
                rv.cand_emb_q7[ok_cnt], rv.cand_cloth_sig[ok_cnt],
                &cus, &ius, &hus, &hdus)) {
            continue;
        }
        *out_crop_us += cus; *out_inf_us += ius; *out_hist_us += hus;
        if (hdus > *out_hold_us) *out_hold_us = hdus;

        rh.cand_gid[ok_cnt]   = (int16_t)cands[i].gid;
        rh.cand_gen16[ok_cnt] = cands[i].gen16;
        /* Pack lv_h & cv box into rh._reserved[0..11] (4 u32s per cand) */
        rh._reserved[ok_cnt * 4u + 0u] = (uint32_t)cands[i].lv_h;
        rh._reserved[ok_cnt * 4u + 1u] = ((uint32_t)(uint16_t)cands[i].cv_cx) | (((uint32_t)(uint16_t)cands[i].cv_cy) << 16);
        rh._reserved[ok_cnt * 4u + 2u] = ((uint32_t)(uint16_t)cands[i].cv_w)  | (((uint32_t)(uint16_t)cands[i].cv_h)  << 16);
        rh._reserved[ok_cnt * 4u + 3u] = (uint32_t)(fhb_now_us() / 1000u); /* ms timestamp */

        if (ok_cnt == 0u) {
            s->last_body_box[0]  = (uint32_t)cands[i].x0;
            s->last_body_box[1]  = (uint32_t)cands[i].y0;
            s->last_body_box[2]  = (uint32_t)cands[i].w;
            s->last_body_box[3]  = (uint32_t)cands[i].h;
            s->body_from_subj_db = (uint32_t)from_db;
            s->last_body_gid     = (uint32_t)cands[i].gid;
            fhb_copy((void *)(uintptr_t)s->last_body_emb_q7, rv.cand_emb_q7[0], Z8_BODYNP_EMB_DIM);
            fhb_copy((void *)(uintptr_t)s->last_body_sig20, rv.cand_cloth_sig[0], Z8_P0_BODY_CLOTH_SIG_BYTES);
        }
        ok_cnt++;
    }
    if (ok_cnt == 0u) return 0;

    /* Compute pairwise peer_hist_max_q15 & peer_emb_max_q15 for Dual-Signal Twin Guard! */
    int16_t max_ph = 0, max_pe = 0;
    for (uint32_t a = 0u; a < ok_cnt; ++a) {
        for (uint32_t b = a + 1u; b < ok_cnt; ++b) {
            int32_t hs = z8_bodynp_cloth_sig20_sim_q15(rv.cand_cloth_sig[a], rv.cand_cloth_sig[b]);
            int32_t es = z8_bodynp_cosine_q7_to_q15_scalar(rv.cand_emb_q7[a], rv.cand_emb_q7[b]);
            if (hs > max_ph) max_ph = (int16_t)hs;
            if (es > max_pe) max_pe = (int16_t)es;
        }
    }
    rh.cand_count        = (uint8_t)ok_cnt;
    rh.infer_us          = *out_inf_us;
    rh.peer_hist_max_q15 = max_ph;
    rh.peer_emb_max_q15  = max_pe;
    rh.cloth_ambig_flag  = (ok_cnt >= 2u && max_ph >= Z8_BODY_PROD_T_CLOTH_HIST_Q15 &&
                            max_pe >= Z8_BODY_PROD_T_CLOTH_EMB_Q15) ? 1u : 0u;
    rh.stat_infers       = s->body_runs;

    z8_p0_body_mbox_t *mb = fhb_p0bd_get();
    if (mb) {
        z8_body_mbox_publish_resp(mb, &rh, &rv);
    }
    return 1;
}
#endif

/* ============================================================================
 * Public People-Mode Slot 36 (FACE_C2_384.BIN via Track H z8_face_c2_zoom)
 * ============================================================================ */

FHB_SEC(z8_fhb1_people_slot36_tick) int z8_fhb1_people_slot36_tick(void) {
#ifndef Z8_BODYNP_HOST_TEST
    volatile z8_fhb1_state_t *s  = fhb_state_get();
    z8_fc2z_state_t          *fc = fhb_fc2z_get();
    volatile z8_bhaf_state_t *bh = (volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
    if (!s || !fc || !bh || bh->magic != Z8_BHAF_MAGIC) return 0;

    uint32_t pv     = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
    uint32_t subj   = *(const volatile uint32_t *)(uintptr_t)((pv != 0u) ? Z8_DRAM_VIDEO_SUBJ_DETECT_VA
                                                                         : Z8_DRAM_PHOTO_SUBJ_DETECT_VA) & 0x0Fu;
    uint32_t disarm = ((bh->ctrl_flags & Z8_BHAF_CTRL_DISARM_REQ) != 0u) ? 1u : 0u;
    if ((bh->ctrl_flags & (Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_PEOPLE_BENCH)) ==
        (Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_PEOPLE_BENCH)) {
        fc->enabled      = 1u;
        fc->bundle_ready = 1u;
    } else {
        fc->enabled = 0u;
    }

    uint32_t act = z8_fc2z_eval_lifecycle(fc, pv, subj, 0u, disarm);
    if (act == Z8_FC2Z_ACT_RESTORE_SLOT29) {
        z8_bhaf_people_active_restore_slot29();
        Z8M1U384ArmState *m1 = (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA;
        if (!m1 || !m1->qdata_clobbered) {
            z8_fc2z_on_slot29_restored(fc);
        }
        return 0;
    }
    if (act != Z8_FC2Z_ACT_RUN) return 0;

    uint32_t tap_seq = 0u, l0_w = 0u, l0_h = 0u, cv_fid = 0u;
    int32_t cv_w = 384, cv_h = 256;
    if (!z8_fp_bird_snapshot_l0(&tap_seq, &l0_w, &l0_h, &cv_fid, &cv_w, &cv_h) ||
        l0_w < 384u || l0_h < 256u) {
        return 0;
    }

    /* Collect live SubjectDb people + active VIP gid (fallback Nikon B1 active e0 bias_gid) + crossing window */
    int32_t vip_gid = -1;
    uint8_t cross_active = 0u;
    const volatile Z8FaceP0ReidMbox *p0mb = (const volatile Z8FaceP0ReidMbox *)(uintptr_t)Z8_P0_REID_MBOX_VA;
    if (p0mb && p0mb->magic == Z8_P0_REID_MBOX_MAGIC) {
        if (p0mb->out.state == (uint8_t)P0_STATE_LOCKED) vip_gid = p0mb->out.active_gid;
        cross_active = p0mb->cross_window_active;
    }
    int32_t b1_e0_gid = -1;
    const volatile Z8AfB1State *b1s = (const volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
    if (b1s && b1s->magic == Z8_AF_B1_MAGIC && b1s->bias_gid >= 0 && b1s->bias_gid < (int32_t)Z8_MAX_GROUPS) {
        b1_e0_gid = b1s->bias_gid;
    }
    int32_t pri_gid = (vip_gid >= 0) ? vip_gid : b1_e0_gid;

    const z8_subject_db_t *db = fhb_get_subject_db();
    z8_fc2z_ipu_person_t ipu[6];
    fhb_zero(ipu, (uint32_t)sizeof(ipu));
    uint32_t n_ipu = 0u;
    if (db && cv_w > 0 && cv_h > 0) {
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS && n_ipu < 6u; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) continue;
            z8_fc2z_ipu_person_t *ip = &ipu[n_ipu];
            int any = 0;
            int8_t bs = grp->part_slot[Z8_CAT_BODY_IND];
            if (bs >= 0 && bs < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                const z8_subject_part_t *p = &db->banks[Z8_CAT_BODY_IND].parts[(uint32_t)bs];
                if (p->state == Z8_SUBJ_STATE_ACTIVE && p->expired_flag == 0u) {
                    z8_rect16_t r = z8_part_get_rect(p);
                    if (r.w > 0 && r.h > 0) {
                        ip->has_body = 1u;
                        ip->body_cx = (int16_t)(((int32_t)r.x * 384) / cv_w);
                        ip->body_cy = (int16_t)(((int32_t)r.y * 256) / cv_h);
                        ip->body_w  = (int16_t)(((int32_t)r.w * 384) / cv_w);
                        ip->body_h  = (int16_t)(((int32_t)r.h * 256) / cv_h);
                        any = 1;
                    }
                }
            }
            int8_t fs = grp->part_slot[Z8_CAT_FACE_IND];
            if (fs >= 0 && fs < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                const z8_subject_part_t *p = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)fs];
                if (p->state == Z8_SUBJ_STATE_ACTIVE && p->expired_flag == 0u) {
                    z8_rect16_t r = z8_part_get_rect(p);
                    if (r.w > 0 && r.h > 0) {
                        ip->has_face = 1u;
                        ip->face_cx = (int16_t)(((int32_t)r.x * 384) / cv_w);
                        ip->face_cy = (int16_t)(((int32_t)r.y * 256) / cv_h);
                        ip->face_w  = (int16_t)(((int32_t)r.w * 384) / cv_w);
                        ip->face_h  = (int16_t)(((int32_t)r.h * 256) / cv_h);
                        any = 1;
                    }
                }
            }
            int8_t les = grp->part_slot[Z8_CAT_LEYE_IND], res = grp->part_slot[Z8_CAT_REYE_IND];
            if ((les >= 0 && db->banks[Z8_CAT_LEYE_IND].parts[(uint32_t)les].state == Z8_SUBJ_STATE_ACTIVE) ||
                (res >= 0 && db->banks[Z8_CAT_REYE_IND].parts[(uint32_t)res].state == Z8_SUBJ_STATE_ACTIVE)) {
                ip->has_eye = 1u;
            }
            if (any) {
                ip->gid    = grp->group_id;
                ip->is_vip = (pri_gid >= 0 && grp->group_id == pri_gid) ? 1u : 0u;
                n_ipu++;
            }
        }
    }

    z8_fc2z_crop_roi_t roi;
    z8_fc2z_select_crop_roi(fc, ipu, n_ipu, l0_w, l0_h, cross_active, &roi);

    /* Optional bench/distant-rescue override (zoom_pct or force_zoom=1) */
    uint32_t zp = bh->reserved_tail[Z8_BHAF_RT_ZOOM_PCT_OVERRIDE];
    if (!roi.active && (z8_bhaf_people_force_zoom_active() || (zp >= 20u && zp <= 100u))) {
        int32_t cw = (zp >= 20u && zp <= 100u) ? (int32_t)((384u * zp) / 100u) : 144;
        int32_t ch = (zp >= 20u && zp <= 100u) ? (int32_t)((256u * zp) / 100u) : 96;
        cw = fhb_clamp32(cw, 96, 384);
        ch = fhb_clamp32(ch, 64, 256);
        roi.active     = 1u;
        roi.trigger    = (n_ipu == 0u) ? Z8_FC2Z_TRIG_RC1 : Z8_FC2Z_TRIG_TINY_FACE;
        roi.target_gid = (pri_gid >= 0) ? pri_gid : ((n_ipu > 0u) ? ipu[0].gid : -1);
        roi.cv_w       = (int16_t)cw;
        roi.cv_h       = (int16_t)ch;
        roi.cv_x0      = (int16_t)((384 - cw) / 2);
        roi.cv_y0      = (int16_t)((256 - ch) / 2);
        roi.zoom_q8    = (uint16_t)((384u * 256u + (uint32_t)(cw >> 1)) / (uint32_t)cw);
        roi.l0_x0      = (int16_t)((((int32_t)roi.cv_x0 * (int32_t)l0_w) / 384) & ~1);
        roi.l0_y0      = (int16_t)((((int32_t)roi.cv_y0 * (int32_t)l0_h) / 256) & ~1);
        roi.l0_w       = (int16_t)((((int32_t)roi.cv_w  * (int32_t)l0_w) / 384) & ~1);
        roi.l0_h       = (int16_t)((((int32_t)roi.cv_h  * (int32_t)l0_h) / 256) & ~1);
    }

    if (!roi.active) {
        return 0;
    }

    const int16_t *fine_p = (const int16_t *)0, *coarse_p = (const int16_t *)0;
    uint32_t f_q24 = 0u, c_q24 = 0u, crop_us = 0u, c2_us = 0u, ovl_off = 0u;
    int rc = z8_bhaf_people_slot36_exec_crop(
        roi.cv_x0, roi.cv_y0, roi.cv_w, roi.cv_h,
        &fine_p, &coarse_p, &f_q24, &c_q24, &crop_us, &c2_us, &ovl_off
    );
    if (rc <= 0 || !fine_p || !coarse_p) {
        return rc;
    }
    fc->qdata_clobbered  = 1u;
    fc->img_buf_mode     = 3u;
    fc->mode3_ovl_off    = ovl_off;
    fc->fine_scale_q24   = f_q24;
    fc->coarse_scale_q24 = c_q24;

    uint64_t td0 = fhb_now_us();
    z8_fc2z_det_t dets[16];
    uint32_t n_dets = z8_fc2z_decode_bc2u_2head_int(
        fine_p, coarse_p, f_q24, c_q24, fc->min_face_score, fc->min_eye_score, dets, 16u
    );
    z8_fc2z_person_out_t people[2];
    uint32_t n_people = z8_fc2z_associate_and_map(
        fc, dets, n_dets, &roi, ipu, n_ipu, l0_w, l0_h, people
    );
    uint32_t dec_us = (uint32_t)(fhb_now_us() - td0);

    uint32_t fid = db ? db->frame_id : cv_fid;
    z8_fc2z_mbox_publish(fc, fid, &roi, people, n_people);
    fc->s36_runs++;
    z8_fc2z_record_timings(fc, c2_us, crop_us + dec_us, 0u, 0u);

    bh->dec_last_us      = dec_us;
    bh->last_c2_dets     = n_dets;
    s->last_s36_crop_us  = crop_us;
    s->last_s36_exec_us  = c2_us;
    s->last_s36_dec_us   = dec_us;
    if (n_people > 0u) s->cur_flags |= Z8_FHB1_FL_FC2Z_RESCUE;
    return 1;
#else
    return 0;
#endif
}

FHB_SEC(z8_fhb1_run_bodynp_and_commit)
void z8_fhb1_run_bodynp_and_commit(int s36_rc, int face_rc, uint32_t *out_elapsed_us) {
#ifndef Z8_BODYNP_HOST_TEST
    volatile z8_fhb1_state_t *s = fhb_state_get();
    const volatile z8_bhaf_state_t *bh = (const volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
    if (!s || !bh || bh->magic != Z8_BHAF_MAGIC) {
        if (out_elapsed_us) *out_elapsed_us = 0u;
        return;
    }

    uint32_t fl = s->cur_flags;
    if (s36_rc > 0) fl |= Z8_FHB1_FL_S36_OK;
    (void)face_rc;

    volatile z8_async_af_telem_t *asy = z8_asy1_get();
    uint32_t body_crop_us = 0u, body_inf_us = 0u, body_hist_us = 0u, body_hold_us = 0u;
    if ((bh->ctrl_flags & Z8_BHAF_CTRL_RUN_BODYNP) != 0u) {
        int32_t vip_gid = -1;
        const volatile Z8FaceP0ReidMbox *p0mb = (const volatile Z8FaceP0ReidMbox *)(uintptr_t)Z8_P0_REID_MBOX_VA;
        if (p0mb && p0mb->magic == Z8_P0_REID_MBOX_MAGIC && p0mb->out.state == (uint8_t)P0_STATE_LOCKED) {
            vip_gid = p0mb->out.active_gid;
        }
        uint64_t t_now_b = fhb_now_us();
        uint32_t el_so_far = (t_now_b >= s->tick_t0_us) ? (uint32_t)(t_now_b - s->tick_t0_us) : 0u;
        int async_split = ((bh->ctrl_flags & Z8_BHAF_CTRL_ASYNC_SPLIT) != 0u);
        uint32_t body_age_ms = 9999u;
        const z8_p0_body_mbox_t *pmb = fhb_p0bd_get();
        if (pmb && pmb->resp_hdr.model_state == Z8_BODY_MODEL_STATE_READY && pmb->resp_hdr.cand_count > 0u) {
            uint32_t now_ms = (uint32_t)(t_now_b / 1000u);
            uint32_t ts_ms  = pmb->resp_hdr._reserved[3];
            if (now_ms >= ts_ms) body_age_ms = now_ms - ts_ms;
        }
        uint32_t max_bodies_now = 2u;
        int defer_body = 0;
        if (async_split) {
            if ((fl & Z8_FHB1_FL_FACENP_OK) != 0u && el_so_far > 22000u && body_age_ms < 180u) {
                defer_body = 1;
            } else if (el_so_far > 25000u && body_age_ms < 150u) {
                defer_body = 1;
            } else if (el_so_far > 16500u) {
                max_bodies_now = 1u;
            }
        }
        if (defer_body) {
            if (asy) asy->ppl_load_shed_body_defers++;
        } else if (fhb_probe_bodies_impl(s, (const z8_subject_db_t *)0, vip_gid, max_bodies_now,
                                         &body_crop_us, &body_inf_us, &body_hist_us, &body_hold_us)) {
            fl |= (Z8_FHB1_FL_BODYNP_OK | Z8_FHB1_FL_BODY_HIST_OK);
            z8_fc2z_state_t *fc = fhb_fc2z_get();
            if (fc) z8_fc2z_record_timings(fc, 0u, 0u, s->cur_facenp_us, body_crop_us + body_inf_us + body_hist_us);
        }
    }

    uint64_t t_end = fhb_now_us();
    uint32_t total_us = (t_end >= s->tick_t0_us) ? (uint32_t)(t_end - s->tick_t0_us) : 0u;
    if (asy) {
        uint32_t ew = asy->ppl_ewma_tick_us;
        asy->ppl_ewma_tick_us = (ew == 0u) ? total_us : ((ew * 3u + total_us) >> 2);
        if (total_us > 33333u) asy->ppl_over_33ms_frames++;
        if ((fl & (Z8_FHB1_FL_S36_OK | Z8_FHB1_FL_FACENP_OK | Z8_FHB1_FL_BODYNP_OK)) ==
            (Z8_FHB1_FL_S36_OK | Z8_FHB1_FL_FACENP_OK | Z8_FHB1_FL_BODYNP_OK)) {
            asy->ppl_all3_same_frame++;
        }
        if ((fl & (Z8_FHB1_FL_S36_OK | Z8_FHB1_FL_FACENP_OK)) != 0u) asy->ppl_real_nn_frames++;
        else if ((fl & Z8_FHB1_FL_BODYNP_OK) != 0u) asy->ppl_pred_hold_frames++;
    }
    s->last_body_crop_us = body_crop_us;
    s->last_body_inf_us  = body_inf_us;
    s->last_body_hist_us = body_hist_us;
    s->last_body_hold_us = body_hold_us;
    s->last_total_us     = total_us;
    s->serial_ticks++;

    uint32_t img_mode = bh->reserved_tail[Z8_BHAF_RT_IMG_BUF_MODE] & 0xFu;
    uint32_t widx = s->write_idx;
    volatile z8_fhb1_entry_t *ent = &s->entries[widx & (Z8_FHB1_RING_CAP - 1u)];
    ent->seq            = widx + 1u;
    ent->t_slot36_us    = (s36_rc > 0) ? bh->c2_last_us : 0u;
    ent->t_facenp_us    = s->cur_facenp_us;
    ent->t_total_us     = total_us;
    ent->t_crop_us      = (s36_rc > 0) ? fhb_u16(bh->reserved_tail[Z8_BHAF_RT_CROP_LAST_US]) : 0u;
    ent->t_dec_us       = (s36_rc > 0) ? fhb_u16(bh->dec_last_us) : 0u;
    ent->t_land5_us     = fhb_u16(s->cur_land5_us);
    ent->t_a1a_us       = fhb_u16(s->cur_a1a_us);
    ent->t_face_tick_us = fhb_u16(s->cur_face_tick_us);
    ent->t_body_crop_us = fhb_u16(body_crop_us);
    ent->t_body_inf_us  = fhb_u16(body_inf_us);
    ent->flags          = (uint16_t)((fl & 0xFFu) | (img_mode << 8));
    __asm__ volatile("dmb ishst" ::: "memory");
    s->write_idx = widx + 1u;

    if (out_elapsed_us) *out_elapsed_us = total_us;
#else
    (void)s36_rc; (void)face_rc;
    if (out_elapsed_us) *out_elapsed_us = 0u;
#endif
}

FHB_SEC(z8_fhb1_ensure_bodynp_probes)
void z8_fhb1_ensure_bodynp_probes(const void *db_void, uint64_t now_us, int32_t vip_gid) {
#ifndef Z8_BODYNP_HOST_TEST
    /* Only run standalone BODYNP prober when not already probed this tick by serial_people */
    if (z8_bhaf_people_serial_active()) return;
    volatile z8_fhb1_state_t *s = fhb_state_get();
    if (!s) return;
    z8_p0_body_mbox_t *mb = fhb_p0bd_get();
    if (mb && mb->resp_hdr.cand_count > 0u) {
        uint32_t now_ms = (uint32_t)(now_us / 1000u);
        uint32_t ts_ms  = mb->resp_hdr._reserved[3];
        if (now_ms >= ts_ms && (now_ms - ts_ms) < 60u) return; /* ~16 Hz standalone BODYNP refresh */
    }
    uint32_t cus = 0u, ius = 0u, hus = 0u, hdus = 0u;
    if (fhb_probe_bodies_impl(s, (const z8_subject_db_t *)db_void, vip_gid, 2u, &cus, &ius, &hus, &hdus)) {
        s->last_body_crop_us = cus;
        s->last_body_inf_us  = ius;
        s->last_body_hist_us = hus;
        s->last_body_hold_us = hdus;
    }
#else
    (void)db_void; (void)now_us; (void)vip_gid;
#endif
}

FHB_SEC(z8_fhb1_fc2z_is_active) int z8_fhb1_fc2z_is_active(void) {
#ifndef Z8_BODYNP_HOST_TEST
    const z8_fc2z_state_t *fc = fhb_fc2z_get();
    return (fc && fc->active != 0u) ? 1 : 0;
#else
    return 0;
#endif
}

FHB_SEC(z8_fhb1_apply_fc2z_to_geom)
void z8_fhb1_apply_fc2z_to_geom(
    uint32_t               db_frame_id,
    uint8_t                camera_rot,
    uint32_t               l0_w,
    uint32_t               l0_h,
    z8_face_geom_result_t *geom_res,
    uint32_t              *io_cand_count,
    uint32_t               max_cands
) {
#ifndef Z8_BODYNP_HOST_TEST
    if (!geom_res || !io_cand_count || l0_w < 384u || l0_h < 256u) return;
    const z8_fc2z_state_t *fc = fhb_fc2z_get();
    if (!fc || !fc->active) return;

    z8_fc2z_mbox_t snap;
    if (!z8_fc2z_mbox_read_snapshot(fc, &snap)) return;
    if (!snap.active || snap.person_count == 0u) return;
    int32_t age = (int32_t)(db_frame_id - snap.frame_id);
    if (age < -2 || age > 2) {
        volatile z8_async_af_telem_t *asy_s = z8_asy1_get();
        if (asy_s) asy_s->ppl_stale_fc2z_drops++;
        return;
    }

    volatile z8_fhb1_state_t *s = fhb_state_get();
    uint32_t cnt = *io_cand_count;
    for (uint32_t k = 0u; k < (uint32_t)snap.person_count && k < 2u; ++k) {
        const z8_fc2z_person_out_t *po = &snap.persons[k];
        if ((po->flags & Z8_FC2Z_PFL_HAS_FACE) == 0u) continue;
        int32_t fx0 = fhb_clamp32(po->face_l0_x0, 0, (int32_t)l0_w - 6);
        int32_t fy0 = fhb_clamp32(po->face_l0_y0, 0, (int32_t)l0_h - 6);
        int32_t fx1 = fhb_clamp32(po->face_l0_x1, fx0 + 6, (int32_t)l0_w);
        int32_t fy1 = fhb_clamp32(po->face_l0_y1, fy0 + 6, (int32_t)l0_h);

        /* Find existing geom_res[] entry by matched_gid or append synthetic RC1 rescue */
        int32_t idx = -1;
        if (po->matched_gid >= 0) {
            for (uint32_t g = 0u; g < cnt; ++g) {
                if (geom_res[g].group_id == po->matched_gid) { idx = (int32_t)g; break; }
            }
        }
        if (idx < 0) {
            if (cnt >= max_cands) continue;
            idx = (int32_t)cnt;
            fhb_zero(&geom_res[idx], (uint32_t)sizeof(z8_face_geom_result_t));
            geom_res[idx].group_id    = (po->matched_gid >= 0) ? po->matched_gid : (24 + (int32_t)k);
            geom_res[idx].status      = Z8_GEOM_OK;
            geom_res[idx].anchor_mode = Z8_GEOM_ANCHOR_FACE_FALLBACK;
            cnt++;
        }

        z8_face_geom_result_t *gr = &geom_res[idx];
        /* Keep a matched native orientation. Rescues start in sensor space. */
        if (camera_rot == 1u || camera_rot == 2u) gr->rot_mode = camera_rot;
        gr->face_lv.x0 = fx0; gr->face_lv.y0 = fy0; gr->face_lv.x1 = fx1; gr->face_lv.y1 = fy1;
        int32_t fw = fx1 - fx0, fh = fy1 - fy0;
        int32_t side = (fw > fh) ? fw : fh;
        int32_t pad  = (side * 15) / 100;
        int32_t cx   = (fx0 + fx1) >> 1, cy = (fy0 + fy1) >> 1;
        int32_t half = (side >> 1) + pad;
        int32_t rx0  = fhb_clamp32(cx - half, 0, (int32_t)l0_w - 6);
        int32_t ry0  = fhb_clamp32(cy - half, 0, (int32_t)l0_h - 6);
        int32_t rx1  = fhb_clamp32(cx + half, rx0 + 6, (int32_t)l0_w);
        int32_t ry1  = fhb_clamp32(cy + half, ry0 + 6, (int32_t)l0_h);

        gr->align_roi_48.x0 = rx0; gr->align_roi_48.y0 = ry0; gr->align_roi_48.x1 = rx1; gr->align_roi_48.y1 = ry1;
        gr->fallback_roi_64 = gr->align_roi_48;
        gr->crop_req.x0 = rx0; gr->crop_req.y0 = ry0; gr->crop_req.x1 = rx1; gr->crop_req.y1 = ry1;
        if ((po->flags & (Z8_FC2Z_PFL_HAS_LEYE | Z8_FC2Z_PFL_HAS_REYE)) != 0u) {
            gr->crop_req.has_eyes = 1;
            int32_t lx = (po->flags & Z8_FC2Z_PFL_HAS_LEYE) ? po->leye_l0_cx : po->reye_l0_cx;
            int32_t ly = (po->flags & Z8_FC2Z_PFL_HAS_LEYE) ? po->leye_l0_cy : po->reye_l0_cy;
            int32_t rx = (po->flags & Z8_FC2Z_PFL_HAS_REYE) ? po->reye_l0_cx : po->leye_l0_cx;
            int32_t ry = (po->flags & Z8_FC2Z_PFL_HAS_REYE) ? po->reye_l0_cy : po->leye_l0_cy;
            if (!gr->rot_mode && lx > 0 && ly > 0 && rx > 0 && ry > 0 &&
                lx < (int32_t)l0_w && rx < (int32_t)l0_w &&
                ly < (int32_t)l0_h && ry < (int32_t)l0_h) {
                gr->rot_mode = z8_face_resolve_rotation(0, gr, lx, ly, rx, ry);
            }
            gr->crop_req.leye_x = (int16_t)lx;
            gr->crop_req.leye_y = (int16_t)ly;
            gr->crop_req.reye_x = (int16_t)rx;
            gr->crop_req.reye_y = (int16_t)ry;
        }
        if (s) s->fc2z_inject_count++;
    }
    *io_cand_count = cnt;
#else
    (void)db_frame_id; (void)camera_rot; (void)l0_w; (void)l0_h; (void)geom_res; (void)io_cand_count; (void)max_cands;
#endif
}

FHB_SEC(z8_fhb1_fill_p0_body_obs)
uint32_t z8_fhb1_fill_p0_body_obs(
    const p0_reid_body_ctx_t *p0_ctx,
    p0_body_obs_t            *out_bodies,
    uint32_t                  max_bodies,
    uint64_t                  now_us
) {
#ifndef Z8_BODYNP_HOST_TEST
    if (!p0_ctx || !out_bodies || max_bodies == 0u) return 0u;
    const z8_p0_body_mbox_t *mb = fhb_p0bd_get();
    if (!mb || mb->resp_hdr.model_state != Z8_BODY_MODEL_STATE_READY || mb->resp_hdr.cand_count == 0u) {
        return 0u;
    }
    uint32_t now_ms = (uint32_t)(now_us / 1000u);
    uint32_t nc = mb->resp_hdr.cand_count;
    if (nc > Z8_P0_BODY_MBOX_MAX_CANDS) nc = Z8_P0_BODY_MBOX_MAX_CANDS;
    if (nc > max_bodies) nc = max_bodies;

    uint32_t n_out = 0u;
    for (uint32_t i = 0u; i < nc; ++i) {
        if (mb->resp_hdr.cand_gid[i] < 0) continue;
        uint32_t ts_ms = mb->resp_hdr._reserved[i * 4u + 3u];
        if (now_ms >= ts_ms && (now_ms - ts_ms) > 200u) {
            volatile z8_async_af_telem_t *asy_sb = z8_asy1_get();
            if (asy_sb) asy_sb->ppl_stale_body_drops++;
            continue;
        }
        p0_body_obs_t *bo = &out_bodies[n_out];
        fhb_zero(bo, (uint32_t)sizeof(*bo));
        bo->gid       = (int32_t)mb->resp_hdr.cand_gid[i];
        bo->gen16     = mb->resp_hdr.cand_gen16[i];
        bo->body_lv_h = (uint16_t)mb->resp_hdr._reserved[i * 4u + 0u];
        uint32_t pxy  = mb->resp_hdr._reserved[i * 4u + 1u];
        uint32_t pwh  = mb->resp_hdr._reserved[i * 4u + 2u];
        bo->cv_cx     = (int16_t)(pxy & 0xFFFFu);
        bo->cv_cy     = (int16_t)((pxy >> 16) & 0xFFFFu);
        bo->cv_w      = (int16_t)(pwh & 0xFFFFu);
        bo->cv_h      = (int16_t)((pwh >> 16) & 0xFFFFu);
        bo->has_body_probe    = 1u;
        bo->cloth_ambig_flag  = mb->resp_hdr.cloth_ambig_flag;
        bo->peer_hist_max_q15 = mb->resp_hdr.peer_hist_max_q15;
        bo->peer_emb_max_q15  = mb->resp_hdr.peer_emb_max_q15;
        bo->emb_q7            = mb->resp_vec.cand_emb_q7[i];
        bo->cloth_sig         = mb->resp_vec.cand_cloth_sig[i];
        bo->body_sim_q15      = p0_ctx->vip_tpl.tpl_valid
                              ? (int16_t)z8_bodynp_cosine_q7_to_q15_scalar(
                                    mb->resp_vec.cand_emb_q7[i], p0_ctx->vip_tpl.vip_body_q7)
                              : (int16_t)P0_REID_SIM_INVALID;
        n_out++;
    }
    return n_out;
#else
    (void)p0_ctx; (void)out_bodies; (void)max_bodies; (void)now_us;
    return 0u;
#endif
}

FHB_SEC(z8_fhb1_publish_p0_body_telem)
void z8_fhb1_publish_p0_body_telem(
    const p0_reid_body_ctx_t *p0_ctx,
    const p0_tick_out_t      *out,
    uint64_t                  now_us
) {
#ifndef Z8_BODYNP_HOST_TEST
    if (!p0_ctx || !out) return;
    z8_p0_body_mbox_t *mb = fhb_p0bd_get();
    if (!mb) return;
    fhb_copy(&mb->tpl, &p0_ctx->vip_tpl, (uint32_t)sizeof(z8_body_mbox_tpl_t));
    /* Publish live p0_reid_body_fsm multimodal snapshot in P0BD +0x280 (reserved[0..15]) */
    mb->reserved[0]  = 0x4D534642u; /* 'BFSM' */
    mb->reserved[1]  = (uint32_t)(now_us / 1000u);
    mb->reserved[2]  = (uint32_t)out->active_gid;
    mb->reserved[3]  = (uint32_t)out->active_person;
    mb->reserved[4]  = ((uint32_t)out->state) | (((uint32_t)out->modality_regime) << 8) |
                       (((uint32_t)out->cloth_ambig_active) << 16) | (((uint32_t)out->blue_box_authorized) << 24);
    mb->reserved[5]  = ((uint32_t)(uint16_t)out->active_avg_sim_q15) |
                       (((uint32_t)(uint16_t)out->active_body_sim_q15) << 16);
    mb->reserved[6]  = out->out_flags;
    mb->reserved[7]  = out->back_hold_elapsed_ms;
    mb->reserved[8]  = p0_ctx->telem_body_tpl_updates;
    mb->reserved[9]  = p0_ctx->telem_body_side_fuses;
    mb->reserved[10] = p0_ctx->telem_body_back_holds;
    mb->reserved[11] = p0_ctx->telem_body_cloth_ambigs;
    mb->reserved[12] = p0_ctx->telem_body_hold_timeouts;
    mb->reserved[13] = p0_ctx->telem_body_face_reconfirms;
    mb->reserved[14] = p0_ctx->telem_body_face_veto_revokes;
    mb->reserved[15] = ((uint32_t)p0_ctx->body_cfg.min_body_lv_h) |
                       (((uint32_t)p0_ctx->body_cfg.min_body_lv_h_hd_zoom) << 16);
    {
        volatile z8_async_af_telem_t *asy_t = z8_asy1_get();
        if (asy_t) {
            asy_t->ppl_competing_strict_cnt = p0_ctx->telem_body_cloth_ambigs + p0_ctx->telem_body_face_veto_revokes;
            asy_t->ppl_trusted_hold_cnt     = p0_ctx->telem_body_back_holds;
        }
    }
    __asm__ volatile("dmb ishst" ::: "memory");
#else
    (void)p0_ctx; (void)out; (void)now_us;
#endif
}

FHB_SEC(z8_fhb1_people_worker_step)
int z8_fhb1_people_worker_step(
    int     *io_rc,
    int    (*face_tick_fn)(void),
    uint32_t *out_sleep_ms
) {
#ifndef Z8_BODYNP_HOST_TEST
    if (!z8_bhaf_people_serial_active()) {
        /* Handle People -> Birds/Animal/Video mode-exit or stage=0 Slot 29 restore cleanly! */
        const z8_fc2z_state_t *fc = fhb_fc2z_get();
        if (fc && fc->qdata_clobbered != 0u) {
            (void)z8_fhb1_people_slot36_tick();
        }
        return 0;
    }
    z8_fhb1_on_tick_begin();
    int s36_rc = 0;
    {
        const volatile z8_bhaf_state_t *bh_s = (const volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
        volatile z8_async_af_telem_t *asy_w = z8_asy1_get();
        uint32_t ph = asy_w ? (++asy_w->ppl_split_phase) : 0u;
        int skip_s36_for_budget = 0;
        if (bh_s && (bh_s->ctrl_flags & Z8_BHAF_CTRL_ASYNC_SPLIT) != 0u &&
            asy_w && asy_w->ppl_ewma_tick_us > 31500u && (ph & 1u) != 0u) {
            skip_s36_for_budget = 1;
            asy_w->ppl_load_shed_fnp_defers++;
        }
        if (!skip_s36_for_budget) {
            s36_rc = z8_fhb1_people_slot36_tick();
        }
    }
    int frc = 0;
    if (face_tick_fn) {
        uint64_t tf0 = fhb_now_us();
        frc = face_tick_fn();
        uint64_t tf1 = fhb_now_us();
        z8_fhb1_on_face_tick_done((tf1 >= tf0) ? (uint32_t)(tf1 - tf0) : 0u);
    }
    uint32_t el_us = 0u;
    z8_fhb1_run_bodynp_and_commit(s36_rc, frc, &el_us);
    if (io_rc) *io_rc = (frc > s36_rc) ? frc : s36_rc;
    if (out_sleep_ms) {
        if (z8_bhaf_people_deadline_active()) {
            uint32_t pv_now = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
            uint32_t target_ms = (pv_now != 0u) ? 42u : 33u; /* ~24 Hz in Video, 30 Hz in Photo */
            uint32_t el_ms = el_us / 1000u;
            *out_sleep_ms = (el_ms + 2u < target_ms) ? (target_ms - el_ms) : 2u;
        } else {
            *out_sleep_ms = 0u;
        }
    }
    return 1;
#else
    (void)io_rc; (void)face_tick_fn; (void)out_sleep_ms;
    return 0;
#endif
}
