/* SPDX-License-Identifier: GPL-3.0-only
 * Shared Host ASan/UBSan Hardware, DSP & Neural Mock Harness for Nikon Z8 C 4.63
 * Regression Suites (Suites A, B2, C, D).
 *
 * Includes the REAL production `modules/face-priority/integration/z8_faceprio_worker.c`
 * under Z8_FACEPRIO_HOST_TEST=1 so both internal static 4.63 helpers
 * (fp_facenp_audit_neupro_pcs, fp_audit_gallery_facenp_trust, en_stable_ex,
 * fp_arbitrate_cand_cache, fp_publish_face_telem) and public CPU1 worker
 * entrypoints (z8_faceprio_cpu1_worker_tick, z8_faceprio_enroll_tick) are
 * verified directly against live production code.
 */
#ifndef TESTS463_FP_WORKER_HARNESS_H
#define TESTS463_FP_WORKER_HARNESS_H

#ifndef Z8_FACEPRIO_HOST_TEST
#define Z8_FACEPRIO_HOST_TEST 1
#endif

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_nf_shared.h"
#include "z8_ai_ui_abi.h"
#include "z8_faceprio_abi.h"
#include "z8_face_vault.h"
#include "z8_enroll_hud_card.h"
#include "sq_engine.h"

/* Real production CPU1 worker implementation */
#include "../modules/face-priority/integration/z8_faceprio_worker.c"

/* Host globals referenced by linked EL1 modules (z8_ai_bluebox.c, z8_faceprio_hook.c) */
Z8NfControlState     z8_nf_host_ctrl;
Z8SqRuntimeState     z8_sq_host_state;
uint32_t             z8_sq_host_movie_mode = 0u;
uint32_t             z8_sq_host_liveview_ok = 1u;
uint32_t             z8_sq_host_imenu_open = 0u;
uint64_t             z8_ai_host_now_us = 1000000u;
z8_faceprio_state_t *z8_ai_host_fp_state = NULL;

/* ============================================================================
 * 1. Programmable Hardware / DMA / D-Cache / DSP / Neural Mock State
 * ============================================================================ */

#define HW463_FRAME_MAX_BYTES (512u * 1024u)
#define HW463_MAX_LINES       (HW463_FRAME_MAX_BYTES / 64u)
#define HW463_ARENA_BYTES     0x30000u /* 192 KiB >= REG2_OUT(0x2A000) + 18432 (0x2E800) */
#define HW463_MAX_TAGS        6u
#define HW463_MAX_CIVAC_LOG   64u

typedef struct hw463_civac_rec {
    uintptr_t addr;
    uint32_t  bytes;
} hw463_civac_rec_t;

typedef struct mock_hw463 {
    _Alignas(64) uint8_t raw_y[HW463_FRAME_MAX_BYTES];
    _Alignas(64) uint8_t raw_uv[HW463_FRAME_MAX_BYTES];
    _Alignas(64) uint8_t cached_y[HW463_FRAME_MAX_BYTES];
    _Alignas(64) uint8_t cached_uv[HW463_FRAME_MAX_BYTES];
    uint8_t  ivac_y_lines[HW463_MAX_LINES];
    uint8_t  ivac_uv_lines[HW463_MAX_LINES];
    uint32_t ivac_calls;
    int      allow_cached_alias;

    int      pool_lock_busy;
    int      pool_lock_held;
    uint32_t pool_lock_calls;
    uint32_t pool_unlock_calls;
    int      pool_owns_ok;

    uint64_t clock_us;
    uint64_t inject_at_now_call;
    uint32_t now_calls_in_lock;
    uint64_t inject_jump_us;

    int      c0_available;
    uint64_t c0_seq;
    uint64_t c0_us;

    uint32_t photo_video_sw;
    uint32_t photo_subj_detect;
    uint32_t video_subj_detect;

    /* Per-face-tag programmable embeddings (tag 0..5 encoded in NV12 Y mean!) */
    int8_t   fn_v3_embed[HW463_MAX_TAGS][128];
    int      fn_v3_rc[HW463_MAX_TAGS];
    int8_t   fn_v2_embed[HW463_MAX_TAGS][64];
    int      fn_v2_rc[HW463_MAX_TAGS];
    int8_t   a1a_embed[HW463_MAX_TAGS][64];
    int      a1a_rc[HW463_MAX_TAGS];
    int8_t   facenet_r3_embed[64];
    int      current_roi_tag;

    uint32_t facenp_v3_reg1_calls;
    uint32_t facenp_v3_reg2_calls;
    uint32_t facenp_v2_calls;
    uint32_t a1a_infer_calls;
    uint32_t land5_infer_calls;
    uint32_t facenet_infer_calls;
    uint32_t bird_infer_calls;

    hw463_civac_rec_t civac_log[HW463_MAX_CIVAC_LOG];
    uint32_t          civac_log_cnt;

    uint32_t slot3_magic;
    int      backend_override; /* -1=auto, else z8_face_backend_choice_t */
    int      mock_land5_ok;

    void    *allocs[64];
    uint32_t alloc_count;

    z8_nf_ctrl_view_t    nf_ctrl;
    uint32_t             standby_quiesce;
    z8_faceprio_state_t  fp_state;
    z8_face_gallery_t    fp_gallery;
    int8_t               fp_scratch_32k[32768];
    z8_subject_db_t      subject_db;
    z8_subject_db_t     *subject_db_ptr;
    Z8AiHubState         hub;
    Z8AfB1State          afb1;
    Z8AiUiState          ai_ui;
    z8_fp_a0_state_t     a0_state;
    z8_fp_dv_mbox_t      dv_mbox;
    z8_fp_face_telem_t   face_telem;
    int32_t              ss_selected_gid;
    z8_a1a_model_t       dummy_a1a_mdl;
    z8_land5_model_t     dummy_land5_mdl;
    _Alignas(64) uint8_t slot3_arena[HW463_ARENA_BYTES];
} mock_hw463_t;

static mock_hw463_t g_hw;

static inline uint32_t hw463_crc32(const uint8_t *b, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < n; ++i) {
        crc ^= (uint32_t)b[i];
        for (uint32_t k = 0u; k < 8u; ++k) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

uint32_t z8_ai_crc32_buf(const uint8_t *b, uint32_t n) {
    return hw463_crc32(b, n);
}

uint32_t ext_crc32_ieee(const uint8_t *p, uint32_t n) {
    return hw463_crc32(p, n);
}

static void hw463_free_all(void) {
    for (uint32_t i = 0u; i < g_hw.alloc_count; ++i) {
        free(g_hw.allocs[i]);
        g_hw.allocs[i] = NULL;
    }
    g_hw.alloc_count = 0u;
}

static void *hw463_heap_alloc(uint32_t bytes, uint32_t flags) {
    (void)flags;
    assert(g_hw.alloc_count < 64u);
    void *p = NULL;
    int rc = posix_memalign(&p, 64u, (size_t)bytes ? (size_t)bytes : 64u);
    assert(rc == 0 && p != NULL);
    memset(p, 0, (size_t)bytes);
    g_hw.allocs[g_hw.alloc_count++] = p;
    return p;
}

static uint64_t hw463_now_us(void) {
    if (g_hw.pool_lock_held) {
        g_hw.now_calls_in_lock++;
        if (g_hw.inject_at_now_call != 0u && g_hw.now_calls_in_lock == g_hw.inject_at_now_call) {
            g_hw.clock_us += g_hw.inject_jump_us;
        }
    }
    return g_hw.clock_us;
}

static int hw463_pool_lock_timed(uint32_t tmout_ms) {
    (void)tmout_ms;
    g_hw.pool_lock_calls++;
    assert(!g_hw.pool_lock_held && "Double POOL_MUTEX lock!");
    if (g_hw.pool_lock_busy) return 0;
    g_hw.pool_lock_held = 1;
    g_hw.now_calls_in_lock = 0u;
    return 1;
}

static void hw463_pool_unlock(void) {
    assert(g_hw.pool_lock_held && "Unlock without lock!");
    g_hw.pool_lock_held = 0;
    g_hw.pool_unlock_calls++;
}

static int hw463_pool_owns_source(uintptr_t y_raw) {
    (void)y_raw;
    return g_hw.pool_owns_ok;
}

static uintptr_t hw463_raw_to_cached(uintptr_t raw, size_t bytes) {
    if (!g_hw.allow_cached_alias || bytes == 0u) return 0u;
    uintptr_t ry0 = (uintptr_t)g_hw.raw_y;
    uintptr_t ry1 = ry0 + HW463_FRAME_MAX_BYTES;
    if (raw >= ry0 && raw < ry1 && bytes <= (ry1 - raw)) {
        return (uintptr_t)g_hw.cached_y + (raw - ry0);
    }
    uintptr_t ruv0 = (uintptr_t)g_hw.raw_uv;
    uintptr_t ruv1 = ruv0 + HW463_FRAME_MAX_BYTES;
    if (raw >= ruv0 && raw < ruv1 && bytes <= (ruv1 - raw)) {
        return (uintptr_t)g_hw.cached_uv + (raw - ruv0);
    }
    return 0u;
}

static void hw463_dcache_ivac_range(uintptr_t cached_addr, size_t bytes) {
    if (bytes == 0u) return;
    g_hw.ivac_calls++;
    uintptr_t cy0 = (uintptr_t)g_hw.cached_y;
    uintptr_t cy1 = cy0 + HW463_FRAME_MAX_BYTES;
    uintptr_t cuv0 = (uintptr_t)g_hw.cached_uv;
    uintptr_t cuv1 = cuv0 + HW463_FRAME_MAX_BYTES;
    uint8_t *raw_base = NULL, *cac_base = NULL, *line_map = NULL;
    uintptr_t base_va = 0u;
    if (cached_addr >= cy0 && cached_addr < cy1 && bytes <= (cy1 - cached_addr)) {
        raw_base = g_hw.raw_y; cac_base = g_hw.cached_y; line_map = g_hw.ivac_y_lines; base_va = cy0;
    } else if (cached_addr >= cuv0 && cached_addr < cuv1 && bytes <= (cuv1 - cached_addr)) {
        raw_base = g_hw.raw_uv; cac_base = g_hw.cached_uv; line_map = g_hw.ivac_uv_lines; base_va = cuv0;
    } else {
        assert(0 && "dc ivac outside valid cached plane!");
    }
    size_t start_off = (size_t)(cached_addr - base_va) & ~(size_t)63u;
    size_t end_off   = ((size_t)(cached_addr - base_va) + bytes + 63u) & ~(size_t)63u;
    assert(end_off <= HW463_FRAME_MAX_BYTES);
    for (size_t off = start_off; off < end_off; off += 64u) {
        memcpy(cac_base + off, raw_base + off, 64u);
        line_map[off / 64u] = 1u;
    }
}

static uint32_t hw463_read_photo_video_mode(void) { return g_hw.photo_video_sw; }
static uint32_t hw463_read_subj_detect_mode(uint32_t is_video) {
    return is_video ? g_hw.video_subj_detect : g_hw.photo_subj_detect;
}
static int hw463_read_c0_submit(uint64_t *out_seq, uint64_t *out_us) {
    if (!g_hw.c0_available) return 0;
    *out_seq = g_hw.c0_seq;
    *out_us  = g_hw.c0_us;
    return 1;
}

/* Decode face_tag 0..5 from an NV12 Y plane mean (tag k painted around Y = 36 + k*36) */
static int hw463_decode_tag_from_y(const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (!f || !f->y_plane || f->width == 0u || f->height == 0u) return 0;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 <= x0 || x1 > (int32_t)f->width)  x1 = (int32_t)f->width;
    if (y1 <= y0 || y1 > (int32_t)f->height) y1 = (int32_t)f->height;
    int64_t sum = 0, cnt = 0;
    for (int32_t y = y0; y < y1; y += 2) {
        const uint8_t *row = f->y_plane + (size_t)y * f->y_stride;
        for (int32_t x = x0; x < x1; x += 2) {
            sum += (int64_t)row[x];
            cnt++;
        }
    }
    int32_t mean = (cnt > 0) ? (int32_t)(sum / cnt) : 36;
    int tag = (mean - 18) / 36;
    if (tag < 0) tag = 0;
    if (tag >= (int)HW463_MAX_TAGS) tag = (int)HW463_MAX_TAGS - 1;
    return tag;
}

static int hw463_decode_tag_from_rgb0_64(const int8_t *in_64x64x4) {
    if (!in_64x64x4) return g_hw.current_roi_tag;
    int64_t sum = 0;
    for (uint32_t i = 0u; i < 64u * 64u; i += 4u) {
        sum += (int64_t)((int32_t)in_64x64x4[i * 4u] + 128);
    }
    int32_t mean = (int32_t)(sum / 1024LL);
    int tag = (mean - 18) / 36;
    if (tag < 0) tag = 0;
    if (tag >= (int)HW463_MAX_TAGS) tag = (int)HW463_MAX_TAGS - 1;
    return tag;
}

/* ============================================================================
 * 2. DSP Ops (for REAL z8_facenp_v3_infer_e2e) & Synthetic Z8NP v3 / v2 Builder
 * ============================================================================ */

static void hw463_dsp_civac(void *user, void *addr, uint32_t bytes) {
    (void)user;
    if (g_hw.civac_log_cnt < HW463_MAX_CIVAC_LOG) {
        g_hw.civac_log[g_hw.civac_log_cnt].addr  = (uintptr_t)addr;
        g_hw.civac_log[g_hw.civac_log_cnt].bytes = bytes;
        g_hw.civac_log_cnt++;
    }
}

static int hw463_dsp_run_registry(
    void *user, uint32_t reg_idx, uint32_t reg_dsp_va, uint32_t in_dsp_va, uint32_t out_dsp_va,
    const void *reg_arm_va, uint32_t reg_bytes, const int16_t *in_arm_va, uint32_t in_bytes,
    int16_t *out_arm_va, uint32_t out_bytes
) {
    (void)user; (void)reg_dsp_va; (void)in_dsp_va; (void)out_dsp_va;
    (void)reg_arm_va; (void)reg_bytes; (void)in_arm_va; (void)in_bytes;
    int tag = g_hw.current_roi_tag;
    if (tag < 0 || tag >= (int)HW463_MAX_TAGS) tag = 0;
    if (g_hw.fn_v3_rc[tag] != 0) return g_hw.fn_v3_rc[tag];
    if (reg_idx == 1u) {
        g_hw.facenp_v3_reg1_calls++;
        memset(out_arm_va, 0, out_bytes);
        return 0;
    }
    if (reg_idx == 2u) {
        g_hw.facenp_v3_reg2_calls++;
        memset(out_arm_va, 0, out_bytes);
        /* Populate 64ch x 12x12 quadrants so fp_v3_pyr_pool -> feat[0..127] == fn_v3_embed[tag]*16
         * and identity fc_w_i12 reproduces exact normalized fn_v3_embed[tag]! */
        for (uint32_t j = 0u; j < 128u; ++j) {
            uint32_t c  = j >> 2u;
            uint32_t gy = (j >> 1u) & 1u;
            uint32_t gx = j & 1u;
            int16_t val = (int16_t)((int32_t)g_hw.fn_v3_embed[tag][j] * 16);
            int16_t *sc = out_arm_va + (size_t)c * 144u;
            for (uint32_t dy = 0u; dy < 6u; ++dy) {
                int16_t *row = sc + (size_t)(gy * 6u + dy) * 12u + (size_t)(gx * 6u);
                for (uint32_t dx = 0u; dx < 6u; ++dx) row[dx] = val;
            }
        }
        return 0;
    }
    return -1;
}

static const z8_facenp_dsp_ops_t g_hw463_dsp_ops = {
    .run_registry = hw463_dsp_run_registry,
    .dcache_civac = hw463_dsp_civac,
    .user         = NULL,
};

static inline void hw463_wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void hw463_fill_synth_reg(uint8_t *rb, uint8_t pcs_val, int8_t extra_val) {
    memset(rb, 0, 0x100u);
    hw463_wr_u32_le(rb + 0x08u, 1u);           /* n_tasks = 1 */
    hw463_wr_u32_le(rb + 0x3Cu, 0x5AA5A55Au);  /* NeuPro-S registry magic */
    uint8_t *tu = rb + 0x50u;
    hw463_wr_u32_le(tu + 4u,  0x80u); /* b_off */
    hw463_wr_u32_le(tu + 8u,  0x90u); /* clip_off */
    hw463_wr_u32_le(tu + 12u, 0x90u); /* pcs_off (16 bytes: 0x90..0x9F) */
    hw463_wr_u32_le(tu + 16u, 0xA0u); /* sc_off  (span_cout = 16) */
    hw463_wr_u32_le(tu + 28u, 0xB0u); /* extra_off (16 bytes: 0xB0..0xBF) */
    hw463_wr_u32_le(tu + 32u, 0xC0u); /* desc_off */
    hw463_wr_u32_le(rb + 0xC0u + 20u, 16u * 4u); /* td_cout = 16 */
    for (uint32_t co = 0u; co < 16u; ++co) {
        rb[0x90u + co] = pcs_val;
        rb[0xB0u + co] = (uint8_t)extra_val;
    }
}

/* Build a valid 64B-aligned Z8NP v3 (128-D) container with diagonal identity FC head
 * and programmable pcs_val / extra_val for exact end-to-end host tests. */
static uint8_t *hw463_build_synth_facenp_v3(uint8_t pcs_val, int8_t extra_val, uint32_t *out_bytes) {
    const uint32_t stem_off  = 0x0100u;
    const uint32_t stem_sz   = Z8_FACENP_V3_STEM_BYTES; /* 14656 = 0x3940 -> end 0x3A40 */
    const uint32_t reg1_off  = (stem_off + stem_sz + 63u) & ~63u;
    const uint32_t reg1_sz   = 0x0100u;
    const uint32_t reg2_off  = reg1_off + reg1_sz;
    const uint32_t reg2_sz   = 0x0100u;
    const uint32_t head_off  = reg2_off + reg2_sz;
    const uint32_t head_sz   = Z8_FACENP_V3_HEAD_BYTES; /* 98816 */
    const uint32_t total_sz  = head_off + head_sz;

    uint8_t *buf = (uint8_t *)hw463_heap_alloc(total_sz, 0u);
    Z8FaceNpHeader *hdr = (Z8FaceNpHeader *)buf;
    hdr->magic           = Z8_FACENP_MAGIC;
    hdr->version         = Z8_FACENP_V3_VERSION;
    hdr->flags           = 0u;
    hdr->total_bytes     = total_sz;
    hdr->stem_off        = stem_off;
    hdr->stem_bytes      = stem_sz;
    hdr->reg1_off        = reg1_off;
    hdr->reg1_bytes      = reg1_sz;
    hdr->reg2_off        = reg2_off;
    hdr->reg2_bytes      = reg2_sz;
    hdr->head_off        = head_off;
    hdr->head_bytes      = head_sz;
    hdr->in_w            = 96u;
    hdr->in_h            = 96u;
    hdr->reg1_in_stride_x  = 24u;
    hdr->reg1_out_stride_x = 24u;
    hdr->reg2_in_stride_x  = 12u;
    hdr->reg2_out_stride_x = 12u;
    hdr->stem_out_min    = -32768;
    hdr->stem_out_max    =  32767;
    hdr->bridge_clip_min = -32768;
    hdr->bridge_clip_max =  32767;
    hdr->bridge_mul      = 16384;
    hdr->bridge_shift    = 0;
    hdr->bridge_out_min  = -32768;
    hdr->bridge_out_max  =  32767;
    hdr->head_rshift     = 0u;

    hw463_fill_synth_reg(buf + reg1_off, pcs_val, extra_val);
    hw463_fill_synth_reg(buf + reg2_off, pcs_val, extra_val);

    /* Pack exact identity diagonal w(j, j) = +1 into 12-bit packed fc_w_i12 */
    Z8FaceNpV3HeadBlob *head = (Z8FaceNpV3HeadBlob *)(buf + head_off);
    for (uint32_t j = 0u; j < 128u; ++j) {
        head->fc_bias[j] = 0;
        uint8_t *row = head->fc_w_i12 + (size_t)j * 768u;
        uint32_t pair = j >> 1u;
        if ((j & 1u) == 0u) {
            row[pair * 3u + 0u] = 1u; /* w0 = +1 */
        } else {
            row[pair * 3u + 1u] = 1u; /* w1 = +1 */
        }
    }

    hdr->payload_crc32 = hw463_crc32(buf + 256u, total_sz - 256u);
    hdr->header_crc32  = 0u;
    hdr->header_crc32  = hw463_crc32(buf, 256u);
    if (out_bytes) *out_bytes = total_sz;
    return buf;
}

static uint8_t *hw463_build_synth_facenp_v2(uint8_t pcs_val, uint32_t *out_bytes) {
    const uint32_t reg1_off = 0x0100u;
    const uint32_t reg2_off = 0x0200u;
    const uint32_t total_sz = 0x0400u;
    uint8_t *buf = (uint8_t *)hw463_heap_alloc(total_sz, 0u);
    Z8FaceNpHeader *hdr = (Z8FaceNpHeader *)buf;
    hdr->magic       = Z8_FACENP_MAGIC;
    hdr->version     = Z8_FACENP_V2_VERSION;
    hdr->total_bytes = total_sz;
    hdr->reg1_off    = reg1_off;
    hdr->reg1_bytes  = 0x0100u;
    hdr->reg2_off    = reg2_off;
    hdr->reg2_bytes  = 0x0100u;
    hdr->in_w        = 96u;
    hdr->in_h        = 64u;
    hw463_fill_synth_reg(buf + reg1_off, pcs_val, 0);
    hw463_fill_synth_reg(buf + reg2_off, pcs_val, 0);
    hdr->payload_crc32 = hw463_crc32(buf + 256u, total_sz - 256u);
    hdr->header_crc32  = 0u;
    hdr->header_crc32  = hw463_crc32(buf, 256u);
    if (out_bytes) *out_bytes = total_sz;
    return buf;
}

/* ============================================================================
 * 3. External Neural / Crop / Align Stubs Linked with z8_faceprio_worker.c
 * ============================================================================ */

void z8_facenet_infer_neon(const z8_facenet_model_t *m, const int8_t *in, int8_t *scr, int8_t out[64]) {
    (void)m; (void)in; (void)scr;
    g_hw.facenet_infer_calls++;
    memcpy(out, g_hw.facenet_r3_embed, 64u);
}

void z8_reid_match_gallery(
    const z8_face_gallery_t *g, const int8_t emb[64], int32_t th, int32_t mg, int32_t un, z8_reid_match_t *o
) {
    (void)g; (void)emb; (void)th; (void)mg; (void)un;
    o->person_idx = -1; o->best_sim_q15 = -32768; o->second_sim_q15 = -32768; o->priority_rank = 255u;
}

int z8_reid_worker_step(
    volatile z8_faceprio_state_t *st, const z8_subject_db_t *db, const z8_facenet_model_t *m,
    const z8_face_gallery_t *g, const z8_nv12_frame_t *fr, int32_t cw, int32_t ch,
    int8_t *cb, int8_t *sc, int32_t un, uint32_t el
) {
    (void)st; (void)db; (void)m; (void)g; (void)fr; (void)cw; (void)ch; (void)cb; (void)sc; (void)un; (void)el;
    return 0;
}

int z8_nv12_sim_align_64x64_rgb0(
    const z8_nv12_frame_t *frame, const int32_t src_lm_q8[10], int8_t *out_64x64x4, z8_sim_xform_q12_t *out_xf
) {
    (void)src_lm_q8;
    int tag = hw463_decode_tag_from_y(frame, 0, 0, (int32_t)frame->width, (int32_t)frame->height);
    g_hw.current_roi_tag = tag;
    int8_t fill = (int8_t)((36 + tag * 36) - 128);
    if (out_64x64x4) memset(out_64x64x4, (unsigned char)fill, 64u * 64u * 4u);
    if (out_xf) {
        memset(out_xf, 0, sizeof(*out_xf));
        out_xf->a_q12 = 4096;
        out_xf->valid = 1u;
    }
    return 0;
}

int z8_nv12_sim_align_96x64_rgb(
    const z8_nv12_frame_t *frame, const int32_t src_lm_q8[10], int8_t *out_96x64x3, z8_sim_xform_q12_t *out_xf
) {
    (void)src_lm_q8;
    int tag = hw463_decode_tag_from_y(frame, 0, 0, (int32_t)frame->width, (int32_t)frame->height);
    g_hw.current_roi_tag = tag;
    int8_t fill = (int8_t)((36 + tag * 36) - 128);
    if (out_96x64x3) memset(out_96x64x3, (unsigned char)fill, 96u * 64u * 3u);
    if (out_xf) {
        memset(out_xf, 0, sizeof(*out_xf));
        out_xf->a_q12 = 4096;
        out_xf->valid = 1u;
    }
    return 0;
}

int z8_a1a_infer_neon(const z8_a1a_model_t *m, const int8_t *in, int8_t *scr, size_t sb, int8_t out[64]) {
    (void)m; (void)scr; (void)sb;
    g_hw.a1a_infer_calls++;
    int tag = hw463_decode_tag_from_rgb0_64(in);
    if (g_hw.a1a_rc[tag] != 0) return g_hw.a1a_rc[tag];
    memcpy(out, g_hw.a1a_embed[tag], 64u);
    return 0;
}

int z8_a1a_align_and_infer_nv12(
    const z8_land5_model_t *l5, const z8_a1a_model_t *a1, const z8_nv12_frame_t *fr,
    int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t un,
    int8_t *ws, size_t wsb, int8_t out[64], int32_t lm[10]
) {
    (void)l5; (void)a1; (void)un; (void)ws; (void)wsb;
    g_hw.a1a_infer_calls++;
    int tag = hw463_decode_tag_from_y(fr, x0, y0, x1, y1);
    g_hw.current_roi_tag = tag;
    if (lm) {
        int32_t cx = ((x0 + x1) << 7), cy = ((y0 + y1) << 7);
        int32_t dx = ((x1 - x0) << 6), dy = ((y1 - y0) << 6);
        lm[0] = cx - dx / 2; lm[1] = cy - dy / 3;
        lm[2] = cx + dx / 2; lm[3] = cy - dy / 3;
        lm[4] = cx;          lm[5] = cy;
        lm[6] = cx - dx / 3; lm[7] = cy + dy / 2;
        lm[8] = cx + dx / 3; lm[9] = cy + dy / 2;
    }
    if (g_hw.a1a_rc[tag] != 0) return g_hw.a1a_rc[tag];
    memcpy(out, g_hw.a1a_embed[tag], 64u);
    return 0;
}

int z8_land5_infer_neon(const z8_land5_model_t *m, const int8_t *in, int8_t *scr, size_t sb, int32_t out[10]) {
    (void)m; (void)in; (void)scr; (void)sb;
    g_hw.land5_infer_calls++;
    if (!g_hw.mock_land5_ok) return -1;
    out[0] = 1408; out[1] = 1600;
    out[2] = 2688; out[3] = 1600;
    out[4] = 2048; out[5] = 2150;
    out[6] = 1608; out[7] = 2850;
    out[8] = 2488; out[9] = 2850;
    return 0;
}

int z8_nv12_crop_land5_roi_48x48_rgb0(
    const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    int32_t eq, z8_land5_roi_t *r, int8_t *o
) {
    (void)eq;
    if (!g_hw.mock_land5_ok || !f || !f->y_plane || !r || !o) return -1;
    int32_t w = x1 - x0, h = y1 - y0;
    if (w < 8 || h < 8) return -1;
    g_hw.current_roi_tag = hw463_decode_tag_from_y(f, x0, y0, x1, y1);
    r->x0_q8   = x0 << 8;
    r->y0_q8   = y0 << 8;
    r->side_q8 = w << 8;
    int8_t fill = (int8_t)((36 + g_hw.current_roi_tag * 36) - 128);
    memset(o, (unsigned char)fill, 48u * 48u * 4u);
    return 0;
}

void z8_land5_roi_q12_to_frame_q8(const z8_land5_roi_t *r, const int32_t in[10], int32_t out[10]) {
    if (!r || !in || !out) return;
    for (int k = 0; k < 5; ++k) {
        out[2 * k]     = r->x0_q8 + (int32_t)(((int64_t)r->side_q8 * (int64_t)in[2 * k]) >> 12);
        out[2 * k + 1] = r->y0_q8 + (int32_t)(((int64_t)r->side_q8 * (int64_t)in[2 * k + 1]) >> 12);
    }
}

int z8_facenp_infer_e2e_v2(
    const void *b, uint32_t nb, uint32_t dv, const int8_t *in, int8_t *sc, uint32_t sb,
    void *av, uint32_t adv, const z8_facenp_dsp_ops_t *ops, int8_t emb[64],
    int16_t lm5[Z8_FACENP_V2_LM5_OUT_DIM], uint8_t *hlm
) {
    (void)b; (void)nb; (void)dv; (void)in; (void)sc; (void)sb; (void)av; (void)adv; (void)ops;
    (void)lm5; if (hlm) *hlm = 0u;
    g_hw.facenp_v2_calls++;
    int tag = g_hw.current_roi_tag;
    if (tag < 0 || tag >= (int)HW463_MAX_TAGS) tag = 0;
    if (g_hw.fn_v2_rc[tag] != 0) return g_hw.fn_v2_rc[tag];
    memcpy(emb, g_hw.fn_v2_embed[tag], 64u);
    return 0;
}

uint32_t z8_ai_slot3_active_magic(volatile const Z8AiHubState *hub) {
    if (!hub) return 0u;
    return g_hw.slot3_magic;
}

z8_face_backend_choice_t z8_ai_select_face_backend(
    volatile Z8AiHubState *hub, const z8_ai_loader_ops_t *ops,
    z8_subject_detect_mode_t sm, int is_video
) {
    (void)hub; (void)ops; (void)sm; (void)is_video;
    if (g_hw.backend_override >= 0) return (z8_face_backend_choice_t)g_hw.backend_override;
    if (g_hw.slot3_magic == Z8_AI_MAGIC_FACENP &&
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].state == Z8_AI_SLOT_COMMITTED) {
        return Z8_FACE_BACKEND_NEUPRO_XL;
    }
    return Z8_FACE_BACKEND_CPU1_A1A;
}

int z8_birdnp_validate_header_fast(const void *buf, uint32_t bytes) {
    return (buf != NULL && bytes >= 64u) ? Z8_BIRDNP_OK : -1;
}
int z8_birdnp_crop_96x64_nv12(
    const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    int32_t eq, z8_birdnp_crop_box_t *oc, int8_t *o
) {
    (void)f; (void)eq;
    oc->x0_q8 = x0 << 8; oc->y0_q8 = y0 << 8; oc->w_q8 = (x1 - x0) << 8; oc->h_q8 = (y1 - y0) << 8;
    memset(o, 1, 96u * 64u * 3u);
    return Z8_BIRDNP_OK;
}
int z8_birdnp_crop_nv12(
    const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    int32_t eq, uint32_t ow, uint32_t oh, z8_birdnp_crop_box_t *oc, int8_t *o
) {
    (void)ow; (void)oh;
    return z8_birdnp_crop_96x64_nv12(f, x0, y0, x1, y1, eq, oc, o);
}
int z8_birdnp_infer_e2e(
    const void *b, uint32_t nb, uint32_t dv, const int8_t *in, int8_t *sc, uint32_t sb,
    void *av, uint32_t adv, const z8_facenp_dsp_ops_t *ops, Z8BirdNpResult *out_res
) {
    (void)b; (void)nb; (void)dv; (void)in; (void)sc; (void)sb; (void)av; (void)adv; (void)ops;
    g_hw.bird_infer_calls++;
    memset(out_res, 0, sizeof(*out_res));
    return Z8_BIRDNP_OK;
}
int z8_xm6_c2_get_arena_dsp_va(void **out_arena_va, uint32_t *out_arena_dsp_va) {
    if (out_arena_va) *out_arena_va = g_hw.slot3_arena;
    if (out_arena_dsp_va) *out_arena_dsp_va = 0x50000000u;
    return 0;
}

/* ============================================================================
 * 4. Scene / Frame / Model Setup Helpers
 * ============================================================================ */

static void hw463_poison_cached(void) {
    memset(g_hw.cached_y,  0xA5, sizeof(g_hw.cached_y));
    memset(g_hw.cached_uv, 0xA5, sizeof(g_hw.cached_uv));
    memset(g_hw.ivac_y_lines,  0, sizeof(g_hw.ivac_y_lines));
    memset(g_hw.ivac_uv_lines, 0, sizeof(g_hw.ivac_uv_lines));
}

/* Paint a high-contrast sharp textured face patch whose mean Y encodes `tag` (0..5) */
static void hw463_paint_nv12_region(
    uint32_t y_stride, uint32_t lv_w, uint32_t lv_h,
    int32_t x0, int32_t y0, int32_t x1, int32_t y1, int tag
) {
    int32_t base_y = 36 + tag * 36;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)lv_w) x1 = (int32_t)lv_w;
    if (y1 > (int32_t)lv_h) y1 = (int32_t)lv_h;
    for (int32_t y = y0; y < y1; ++y) {
        for (int32_t x = x0; x < x1; ++x) {
            int32_t d = (((x >> 1) ^ (y >> 1)) & 1) ? +16 : -16;
            int32_t v = base_y + d;
            if (v < 4) v = 4;
            if (v > 250) v = 250;
            g_hw.raw_y[(size_t)y * y_stride + (size_t)x] = (uint8_t)v;
        }
    }
}

static void hw463_add_face(
    uint32_t slot, int32_t gid, uint32_t gen_id,
    int16_t cx_cv, int16_t cy_cv, int16_t w_cv, int16_t h_cv,
    int tag, int add_eyes_and_head
) {
    assert(slot < Z8_MAX_GROUPS && slot < Z8_MAX_PARTS_PER_CAT);
    z8_subject_group_t *g = &g_hw.subject_db.groups[slot];
    memset(g, 0, sizeof(*g));
    g->state             = Z8_SUBJ_STATE_ACTIVE;
    g->all_parts_expired = 0u;
    g->group_id          = gid;
    g->generation_id     = gen_id;
    g->selected_part_cat = add_eyes_and_head ? Z8_CAT_LEYE_IND : Z8_CAT_FACE_IND;
    for (uint32_t c = 0u; c < Z8_NUM_CATEGORIES; ++c) g->part_slot[c] = -1;
    g->part_slot[Z8_CAT_FACE_IND] = (int8_t)slot;

    z8_subject_part_t *p = &g_hw.subject_db.banks[Z8_CAT_FACE_IND].parts[slot];
    memset(p, 0, sizeof(*p));
    p->state            = Z8_SUBJ_STATE_ACTIVE;
    p->expired_flag     = 0u;
    p->confidence_score = 920;
    p->pos_src_mode     = Z8_COORD_SRC_DETECTED;
    p->size_src_mode    = Z8_COORD_SRC_DETECTED;
    p->det_cx = p->trk_cx = cx_cv;
    p->det_cy = p->trk_cy = cy_cv;
    p->det_w  = p->trk_w  = w_cv;
    p->det_h  = p->trk_h  = h_cv;
    p->det_valid = 1u;
    p->group_id         = gid;
    p->category_id      = Z8_CAT_FACE_IND;
    p->child_slot_a = p->child_slot_b = p->child_slot_c = -1;
    g_hw.subject_db.banks[Z8_CAT_FACE_IND].active_count++;

    if (add_eyes_and_head) {
        g->part_slot[Z8_CAT_HEAD_IND] = (int8_t)slot;
        z8_subject_part_t *hp = &g_hw.subject_db.banks[Z8_CAT_HEAD_IND].parts[slot];
        *hp = *p;
        hp->category_id = Z8_CAT_HEAD_IND;
        g_hw.subject_db.banks[Z8_CAT_HEAD_IND].active_count++;

        g->part_slot[Z8_CAT_LEYE_IND] = (int8_t)slot;
        z8_subject_part_t *ep = &g_hw.subject_db.banks[Z8_CAT_LEYE_IND].parts[slot];
        *ep = *p;
        ep->category_id = Z8_CAT_LEYE_IND;
        ep->det_w = ep->trk_w = 12;
        ep->det_h = ep->trk_h = 10;
        g_hw.subject_db.banks[Z8_CAT_LEYE_IND].active_count++;
    }

    if ((slot + 1u) > g_hw.subject_db.group_count) {
        g_hw.subject_db.group_count = slot + 1u;
    }

    /* Paint generous NV12 region around mapped LV coordinates (384x256 -> lv_w x lv_h) */
    uint32_t lv_w = g_hw.fp_state.l0_tap.width;
    uint32_t lv_h = g_hw.fp_state.l0_tap.height;
    uint32_t ys   = g_hw.fp_state.l0_tap.y_stride;
    int32_t lcx = (cx_cv * (int32_t)lv_w) / 384;
    int32_t lcy = (cy_cv * (int32_t)lv_h) / 256;
    int32_t lw  = (w_cv  * (int32_t)lv_w) / 384;
    int32_t lh  = (h_cv  * (int32_t)lv_h) / 256;
    hw463_paint_nv12_region(ys, lv_w, lv_h, lcx - lw, lcy - lh, lcx + lw, lcy + lh, tag);
}

static void hw463_reset(uint32_t lv_w, uint32_t lv_h) {
    hw463_free_all();
    memset(&g_hw, 0, sizeof(g_hw));
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_sq_host_state, 0, sizeof(z8_sq_host_state));
    z8_nf_host_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.boot_phase   = Z8_NF_BOOT_ACTIVE;
    z8_nf_host_ctrl.enabled_mask = Z8_NF_MOD_FACEPRIO;

    g_hw.allow_cached_alias = 1;
    g_hw.pool_owns_ok       = 1;
    g_hw.clock_us           = 10000000ULL;
    g_hw.c0_available       = 1;
    g_hw.c0_seq             = 10u;
    g_hw.c0_us              = g_hw.clock_us - 2000ULL;
    g_hw.photo_video_sw     = 0u;
    g_hw.photo_subj_detect  = 2u; /* People */
    g_hw.video_subj_detect  = 2u;
    g_hw.ss_selected_gid    = -1;
    g_hw.backend_override   = -1;
    g_hw.mock_land5_ok      = 1;

    /* Fill UV with neutral 128 and Y with neutral textured background */
    memset(g_hw.raw_uv, 128, sizeof(g_hw.raw_uv));
    hw463_paint_nv12_region(lv_w, lv_w, lv_h, 0, 0, (int32_t)lv_w, (int32_t)lv_h, 2);
    hw463_poison_cached();

    g_hw.nf_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    g_hw.nf_ctrl.boot_phase   = 2u;
    g_hw.nf_ctrl.safe_bypass  = 0u;
    g_hw.nf_ctrl.enabled_mask = Z8_NF_MOD_FACEPRIO;

    g_hw.fp_state.magic                 = Z8_FACEPRIO_STATE_MAGIC;
    g_hw.fp_state.version               = Z8_FACEPRIO_STATE_VERSION;
    g_hw.fp_state.mode                  = Z8_FP_MODE_REID;
    g_hw.fp_state.flags                 = Z8_FP_FLAG_DEFAULT_MASK;
    g_hw.fp_state.confirm_frames        = 3u;
    g_hw.fp_state.hold_frames           = 15u;
    g_hw.fp_state.max_stale_frames      = 15u;
    g_hw.fp_state.sim_thresh_q15        = Z8_FP_DEFAULT_SIM_THRESH_Q15;
    g_hw.fp_state.margin_q15            = Z8_FP_DEFAULT_MARGIN_Q15;
    g_hw.fp_state.hyst_pending_gid      = -1;
    g_hw.fp_state.hyst_active_gid       = -1;
    g_hw.fp_state.last_orig_primary_gid = -1;
    g_hw.fp_state.last_chosen_gid       = -1;
    g_hw.fp_state.reid_out.matched_gid    = -1;
    g_hw.fp_state.reid_out.matched_person = -1;
    g_hw.fp_state.reserved[Z8_FP_RES_MATCHED_PRIO_RANK] = 255u;
    g_hw.fp_state.reserved[Z8_FP_RES_ACTIVE_PRIO_RANK]  = 255u;

    g_hw.fp_state.l0_tap.seq       = 2u;
    g_hw.fp_state.l0_tap.route     = 0u;
    g_hw.fp_state.l0_tap.y_raw     = (uint64_t)(uintptr_t)g_hw.raw_y;
    g_hw.fp_state.l0_tap.uv_raw    = (uint64_t)(uintptr_t)g_hw.raw_uv;
    g_hw.fp_state.l0_tap.width     = (uint16_t)lv_w;
    g_hw.fp_state.l0_tap.height    = (uint16_t)lv_h;
    g_hw.fp_state.l0_tap.y_stride  = (uint16_t)lv_w;
    g_hw.fp_state.l0_tap.uv_stride = (uint16_t)lv_w;

    g_hw.ai_ui.magic                 = Z8_AI_UI_STATE_MAGIC;
    g_hw.ai_ui.enroll_state          = Z8_ENROLL_IDLE;
    g_hw.ai_ui.enroll_target_person  = -1;
    g_hw.ai_ui.enroll_dup_person     = -1;
    g_hw.ai_ui.fp_active_vip_person  = -1;
    g_hw.ai_ui.fp_active_vip_gid     = -1;
    g_hw.ai_ui.fp_sensitivity        = Z8_FP_SENS_STANDARD;
    g_hw.ai_ui.fp_blue_box_on        = 1u;

    g_hw.hub.magic = Z8_AI_HUB_MAGIC;
    g_hw.hub.version = Z8_AI_HUB_VERSION;
    g_hw.dummy_a1a_mdl.magic     = Z8_A1A_MODEL_MAGIC;
    g_hw.dummy_a1a_mdl.version   = Z8_A1A_MODEL_VERSION;
    g_hw.dummy_land5_mdl.magic   = Z8_LAND5_MAGIC;
    g_hw.dummy_land5_mdl.version = Z8_LAND5_VERSION;

    g_hw.subject_db.frame_id = 100u;
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) g_hw.subject_db.groups[i].group_id = -1;
    g_hw.subject_db_ptr = &g_hw.subject_db;

    z8_ai_host_fp_state = &g_hw.fp_state;

    z8_fp_worker_host_env_t env;
    memset(&env, 0, sizeof(env));
    env.nf_ctrl               = &g_hw.nf_ctrl;
    env.standby_quiesce       = &g_hw.standby_quiesce;
    env.fp_state              = &g_hw.fp_state;
    env.fp_gallery            = &g_hw.fp_gallery;
    env.fp_scratch_32k        = g_hw.fp_scratch_32k;
    env.subject_db_ptr        = &g_hw.subject_db_ptr;
    env.cv_frame_w            = 384;
    env.cv_frame_h            = 256;
    env.heap_alloc            = hw463_heap_alloc;
    env.pool_lock_timed       = hw463_pool_lock_timed;
    env.pool_unlock           = hw463_pool_unlock;
    env.pool_owns_source      = hw463_pool_owns_source;
    env.now_us                = hw463_now_us;
    env.hub                   = &g_hw.hub;
    env.afb1                  = &g_hw.afb1;
    env.slot3_arena_va        = g_hw.slot3_arena;
    env.slot3_arena_dsp_va    = 0x50000000u;
    env.dsp_ops               = &g_hw463_dsp_ops;
    env.ss_selected_gid       = &g_hw.ss_selected_gid;
    env.ai_ui                 = &g_hw.ai_ui;
    env.raw_to_cached         = hw463_raw_to_cached;
    env.dcache_ivac_range     = hw463_dcache_ivac_range;
    env.read_photo_video_mode = hw463_read_photo_video_mode;
    env.read_subj_detect_mode = hw463_read_subj_detect_mode;
    env.read_c0_submit        = hw463_read_c0_submit;
    z8_faceprio_worker_set_host_env(&env);
    z8_faceprio_worker_set_host_dv_mbox(&g_hw.dv_mbox);
    z8_faceprio_worker_set_host_face_telem(&g_hw.face_telem);
    g_fp_host_af_in_focus      = 1u;
    g_fp_host_gyro_state       = Z8_CV_MOTION_MULTI_STATIC;
    g_fp_host_ss_manual_active = 0u;
    g_fp_host_af_raw_pair      = NULL;

    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(1);
    assert(ctx != NULL);
    ctx->model.magic = Z8_FACE_MODEL_MAGIC;
}

static void hw463_mount_models(
    const void *facenp_ptr, uint32_t facenp_bytes, uint32_t facenp_crc,
    int mount_a1a, int mount_land5
) {
    if (facenp_ptr && facenp_bytes >= 256u) {
        g_hw.slot3_magic = Z8_AI_MAGIC_FACENP;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].state          = Z8_AI_SLOT_COMMITTED;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].target_va      = (uint64_t)(uintptr_t)facenp_ptr;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].target_offset  = 0u;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].payload_bytes  = facenp_bytes;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].computed_crc32 = facenp_crc;
    } else {
        g_hw.slot3_magic = 0u;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].state          = Z8_AI_SLOT_EMPTY;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].target_va      = 0u;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].target_offset  = 0u;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].payload_bytes  = 0u;
        g_hw.hub.slots[Z8_AI_SLOT_FACENP].computed_crc32 = 0u;
    }
    if (mount_a1a) {
        g_hw.hub.slots[Z8_AI_SLOT_FACE_A1A].state     = Z8_AI_SLOT_COMMITTED;
        g_hw.hub.slots[Z8_AI_SLOT_FACE_A1A].target_va = (uint64_t)(uintptr_t)&g_hw.dummy_a1a_mdl;
    } else {
        g_hw.hub.slots[Z8_AI_SLOT_FACE_A1A].state     = Z8_AI_SLOT_EMPTY;
        g_hw.hub.slots[Z8_AI_SLOT_FACE_A1A].target_va = 0u;
    }
    if (mount_land5) {
        g_hw.hub.slots[Z8_AI_SLOT_FACE_LAND5].state     = Z8_AI_SLOT_COMMITTED;
        g_hw.hub.slots[Z8_AI_SLOT_FACE_LAND5].target_va = (uint64_t)(uintptr_t)&g_hw.dummy_land5_mdl;
    } else {
        g_hw.hub.slots[Z8_AI_SLOT_FACE_LAND5].state     = Z8_AI_SLOT_EMPTY;
        g_hw.hub.slots[Z8_AI_SLOT_FACE_LAND5].target_va = 0u;
    }
}

static void hw463_advance_tick(uint64_t dt_us, int high_fps_120hz) {
    g_hw.clock_us += dt_us;
    g_hw.c0_seq++;
    if (high_fps_120hz) {
        /* 120 Hz C0 cadence (< 14 ms) -> worker enters max_copy == 1 mode */
        g_hw.c0_us = g_hw.clock_us - 1000ULL;
    } else {
        g_hw.c0_us = g_hw.clock_us - 2000ULL;
    }
    g_hw.subject_db.frame_id++;
    g_hw.fp_state.l0_tap.seq += 2u;
    hw463_poison_cached();
}

/* Construct a normalized unit-ish Q7 vector along basis direction `axis` (or mix of two orthogonal axes) */
static void hw463_make_unit_vec(int8_t *dst, uint32_t dim, uint32_t axis_a, int32_t w_a, uint32_t axis_b, int32_t w_b) {
    memset(dst, 0, dim);
    if (axis_a < dim) dst[axis_a] = (int8_t)w_a;
    if (axis_b < dim && axis_b != axis_a) dst[axis_b] = (int8_t)w_b;
}

#endif /* TESTS463_FP_WORKER_HARNESS_H */
