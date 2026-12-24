#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""End-to-End C-to-Python Verification Suite for tools/z8_diag_decode.py (Phase 1.1).

Compiles & links the real firmware C implementation (core/diag/z8_diag_d1.c)
with -DZ8_DIAG_HOST_TEST inside a temporary directory, emits real FWEXT/DIAG/
binary directories for all 11 diagnostic hypotheses plus all Phase 1.1
TLVs (CARD/ECFG/NBOD/BRDC/PCRS), standalone LAST_OP.BIN, TRIG_PREV_CRASH,
TRIG_STALL, 'MFBX' boxes, PBF_SAVE 21..26 / PBF_Q_VERIFY / PBF_DUP / PBF_BUSY,
and new HEAL_* events — plus verifies real QEMU 11.1.1 artifacts!
"""

from __future__ import annotations

import json
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path
from typing import Dict

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
SRC_ROOT = REPO_ROOT
QEMU_SAMPLE_DIR = REPO_ROOT / "artifacts_qemu_sample"

sys.path.insert(0, str(TOOLS_DIR))
import z8_diag_decode as dec  # noqa: E402


C_FIXTURE_GENERATOR = r"""
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "z8_diag_d1.h"
#include "z8_nf_shared.h"
#include "z8_p0_dcf_cap.h"
#include "z8_pbface.h"
#include "z8_ai_ui_abi.h"
#include "v71r7_lut_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_p0_ux_bridge.h"
#include "z8_faceprio_abi.h"
#include "z8_hdf_async.h"
#include "z8_photo_perf_telem.h"
#include "sq_engine.h"

/* Satisfy extern symbols when headers declare host mocks under V71R7_HOST_TEST */
Z8NfControlState z8_nf_host_ctrl;
Z8FpF2State      z8_fp_f2_host_state;
Z8P0DcfCapMbox   z8_p0_dcf_cap_host_mbox;
Z8SqRuntimeState z8_sq_host_state;
uint8_t          v71r7_host_dram_region[0x4000];

typedef struct {
    char     root_dir[512];
    uint64_t now_us;
    uint16_t core_id;
    char     active_drv;
    void    *allocs[16];
    uint32_t alloc_cnt;

    /* Optional separate physical A:/B: roots for CARD TLV tests */
    int      separate_phys_roots;

    Z8DiagAnchor        anchor;
    Z8NfControlState    nf_ctrl;
    uint32_t            csl1[20];
    uint32_t            stby_words[7];
    Z8AiHubState        hub;
    Z8AiExtSlotsState   ext_slots;
    Z8AiResGuardState   rg45;
    Z8AiLoaderStageMeta ldr_meta;
    Z8C2VideoState      c2v1;
    uint32_t            c2l3[64];
    Z8FaceP0UxMbox      p0ux;
    Z8P0DcfCapMbox      p0dc;
    uint32_t            afb1[64];
    uint32_t            bhaf[128];
    Z8HdfAsyncTelem     hda1;
    Z8PhotoPerfTelem    fpt1;
    Z8SqRuntimeState    sq_state;
    z8_faceprio_state_t fp_state;
    Z8AiUiState         ai_ui;
    uint32_t            slot3_telem[8];
    FxZ8FlightRecord    fx_ring[64];
    uint64_t            fx_head;
    FxZ8Heartbeat       fx_hb[8];
    FxZ8WatchdogStatus  fx_wd;
    uint8_t             live_rt[20480];
    uint32_t            c2_state;
    uint8_t             c2_fw2;
    uint8_t             c2_fault;
    uint32_t            c2_mb[4];
    uint32_t            photo_vid;
    uint32_t            subj_photo;
    uint32_t            subj_video;
    uint32_t            af_area;

    /* Phase 1.1 mock fields */
    uint32_t            phys_reg_a;
    uint32_t            phys_reg_b;
    Z8FpF2State         fpf2;
    uint32_t            focus_mode;
    uint32_t            pic_review;
    uint32_t            c64_photo_pc;
    uint32_t            c64_video_pc;
    uint8_t             af_in_focus;
    uint32_t            usb_conn;
    uint32_t            standby_kept;
    uint32_t            pb_io_inflight;
    int                 fill_rich_ecfg;
    V71r7PvTelem        pvtr;

    /* AFDM / AFST mock DRAM blocks (zero-initialized unless populated by scenario 19) */
    uint8_t             asy1[256];
    uint8_t             m1b1[1024];
    uint8_t             ahd1[2112];
    uint8_t             fc2z[512];
    uint8_t             ac2z[512];
    uint8_t             zrb1[128];
    uint8_t             zsp1[384];
    uint8_t             cvt1[1024];
    uint8_t             b1l4_mbox[32];
    uint8_t             b1l4_telem[16];
    uint8_t             osb1[64];
    uint8_t             pln1[64];

    Z8DiagHostOps       ops;
} GenEnv;

static void buf_wr32(uint8_t *buf, size_t off, uint32_t v) { memcpy(buf + off, &v, 4u); }
static void buf_wri32(uint8_t *buf, size_t off, int32_t v) { memcpy(buf + off, &v, 4u); }
static void buf_wr16(uint8_t *buf, size_t off, uint16_t v) { memcpy(buf + off, &v, 2u); }
static void buf_wri16(uint8_t *buf, size_t off, int16_t v) { memcpy(buf + off, &v, 2u); }
static void buf_wr8(uint8_t *buf, size_t off, uint8_t v) { buf[off] = v; }

static void map_card_path(const GenEnv *e, const char *card_path, char out[768], int phys_mode) {
    char drv = 'A';
    const char *rel = card_path;
    if (rel[0] && rel[1] == ':') {
        drv = rel[0];
        rel += 2;
        if (*rel == '\\' || *rel == '/') rel++;
    }
    int n;
    if (phys_mode && e->separate_phys_roots) {
        n = snprintf(out, 768, "%s/phys_%c/", e->root_dir, drv);
    } else {
        n = snprintf(out, 768, "%s/", e->root_dir);
    }
    assert(n > 0 && n < 700);
    char *dst = out + n;
    for (; *rel && (dst - out) < 766; ++rel) {
        *dst++ = (*rel == '\\') ? '/' : *rel;
    }
    *dst = '\0';
}

static void mkdir_p(const char *path) {
    char tmp[768];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static void touch_file(const char *path) {
    char tmp[768];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    char *sl = strrchr(tmp, '/');
    if (sl) { *sl = '\0'; mkdir_p(tmp); }
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    fputc(0, fp);
    fclose(fp);
}

static uint64_t cb_now_us(void *ctx) { return ((GenEnv *)ctx)->now_us; }
static uint16_t cb_core(void *ctx)   { return ((GenEnv *)ctx)->core_id; }
static char     cb_drv(void *ctx)    { return ((GenEnv *)ctx)->active_drv; }
static uint32_t cb_bid(void *ctx)    { (void)ctx; return UINT32_C(0x05BDE1A3); }

static void *cb_alloc(void *ctx, uint32_t bytes) {
    GenEnv *e = (GenEnv *)ctx;
    void *p = calloc(1, bytes);
    assert(p && e->alloc_cnt < 16);
    e->allocs[e->alloc_cnt++] = p;
    return p;
}

static void cb_dly_ms(void *ctx, uint32_t ms) {
    ((GenEnv *)ctx)->now_us += (uint64_t)ms * 1000ULL;
}

static void cb_requeue(void *ctx, char drv) { (void)ctx; (void)drv; }

static uint32_t cb_mkdir(void *ctx, const char *path) {
    char p[768];
    map_card_path((const GenEnv *)ctx, path, p, 0);
    mkdir_p(p);
    return 0u;
}

static int32_t cb_open(void *ctx, const char *path, uint32_t flags, uint32_t mode) {
    (void)mode;
    char p[768];
    map_card_path((const GenEnv *)ctx, path, p, 0);
    int ofl = (flags != 0u) ? (O_CREAT | O_TRUNC | O_WRONLY) : O_RDONLY;
    if (flags != 0u) {
        char *slash = strrchr(p, '/');
        if (slash) { *slash = '\0'; mkdir_p(p); *slash = '/'; }
    }
    int fd = open(p, ofl, 0644);
    return (fd < 0) ? -1 : (int32_t)fd;
}

static int32_t cb_phys_open(void *ctx, const char *path, uint32_t flags, uint32_t mode) {
    (void)flags; (void)mode;
    char p[768];
    map_card_path((const GenEnv *)ctx, path, p, 1);
    int fd = open(p, O_RDONLY, 0644);
    return (fd < 0) ? -1 : (int32_t)fd;
}

static int cb_phys_dir_exists(void *ctx, const char *path) {
    char p[768];
    map_card_path((const GenEnv *)ctx, path, p, 1);
    struct stat st;
    return (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
}

static void cb_ecfg_fill(void *ctx, Z8DiagTlvEcfg *out) {
    const GenEnv *e = (const GenEnv *)ctx;
    if (!e->fill_rich_ecfg) return;
    out->fs_film_style      = 3u;
    out->fs_hdf_level       = 2u;
    out->fs_hdf_style       = 1u;
    out->fs_zf_intensity    = 4u;
    out->fs_zf_size         = 2u;
    out->fs_apply_mode      = 1u;
    out->fs_xm6_mode        = 1u;
    out->fs_wysiwyg_preview = 1u;
    out->fs_raw_apply       = 2u;
    out->fs_live_link       = 1u;
    out->lut_master_on      = 1u;
    out->lut_stage_mask     = 0x05u;
    out->lp_requested       = 1u;
    out->lp_mute            = 1u;
    out->lp_pb_key          = 2u;
    out->lp_storage_target  = 1u;
}

static uint32_t cb_read(void *ctx, int32_t fd, void *buf, uint32_t bytes, uint32_t *got) {
    (void)ctx;
    ssize_t r = read(fd, buf, bytes);
    if (r < 0) { *got = 0; return 1u; }
    *got = (uint32_t)r;
    return 0u;
}

static uint32_t cb_write(void *ctx, int32_t fd, const void *buf, uint32_t bytes, uint32_t *done) {
    (void)ctx;
    ssize_t w = write(fd, buf, bytes);
    if (w < 0) { *done = 0; return 1u; }
    *done = (uint32_t)w;
    return 0u;
}

static uint32_t cb_close(void *ctx, int32_t fd) {
    (void)ctx;
    return (close(fd) == 0) ? 0u : 1u;
}

static uint32_t cb_remove(void *ctx, const char *path) {
    char p[768];
    map_card_path((const GenEnv *)ctx, path, p, 0);
    return (unlink(p) == 0 || errno == ENOENT) ? 0u : 1u;
}

static uint32_t cb_rename(void *ctx, const char *from, const char *to) {
    char pf[768], pt[768];
    map_card_path((const GenEnv *)ctx, from, pf, 0);
    map_card_path((const GenEnv *)ctx, to, pt, 0);
    return (rename(pf, pt) == 0) ? 0u : 1u;
}

static void env_free(GenEnv *e) {
    for (uint32_t i = 0; i < e->alloc_cnt; ++i) free(e->allocs[i]);
    e->alloc_cnt = 0;
}

static void env_init_ex(GenEnv *e, const char *base_dir, const char *scenario, int auto_boot) {
    memset(e, 0, sizeof(*e));
    snprintf(e->root_dir, sizeof(e->root_dir), "%s/%s", base_dir, scenario);
    mkdir_p(e->root_dir);
    e->now_us = 1000000ULL;
    e->core_id = 1u;
    e->active_drv = 'A';

    e->phys_reg_a = 2u; /* bit1=1 -> A present */
    e->phys_reg_b = 1u; /* bit0=1 -> B absent  */

    e->nf_ctrl.magic           = Z8_NF_CTRL_MAGIC;
    e->nf_ctrl.boot_phase      = Z8_NF_BOOT_ACTIVE;
    e->nf_ctrl.enabled_mask    = Z8_NF_MOD_ALL;
    e->nf_ctrl.active_drive    = 1u;
    e->nf_ctrl.preferred_drive = 0u;
    e->nf_ctrl.c64_limit       = 64u;
    e->nf_ctrl.c64_status      = Z8_NF_C64_READY;
    e->nf_ctrl.portrait_on     = 1u;
    e->nf_ctrl.boot_cfg_loaded = 0x3Fu;
    e->nf_ctrl.reserved[Z8_NF_RES_FP_MODE_MIRROR] = 3u;
    e->nf_ctrl.reserved[Z8_NF_RES_C2_MENU_WORD]   = 1u | (2u << 16);

    e->csl1[0]  = 0x314C5343u;
    e->csl1[1]  = 1u;
    e->csl1[16] = 1u;
    e->csl1[17] = 3u;

    e->hub.magic            = Z8_AI_HUB_MAGIC;
    e->hub.version          = 1u;
    e->hub.loader_state     = Z8_AI_LDR_IDLE;
    e->hub.drive_letter     = 'A';
    e->hub.snap_reserved[4] = 'A';
    for (uint32_t i = 0; i < 4; ++i) {
        e->hub.slots[i].slot_id       = i;
        e->hub.slots[i].state         = Z8_AI_SLOT_COMMITTED;
        e->hub.slots[i].payload_bytes = 500000u + i * 10000u;
        e->hub.slots[i].computed_crc32= 0x11223300u + i;
    }

    e->ext_slots.magic          = Z8_AI_EXT_SLOTS_MAGIC;
    e->ext_slots.version        = 1u;
    e->ext_slots.slot_base      = 4u;
    e->ext_slots.slot_count     = 4u;
    e->ext_slots.committed_mask = 0x0Fu;
    for (uint32_t i = 0; i < 4; ++i) {
        e->ext_slots.slots[i].slot_id = 4u + i;
        e->ext_slots.slots[i].state   = Z8_AI_SLOT_COMMITTED;
    }

    e->rg45.magic   = Z8_AI_RES_GUARD_MAGIC;
    e->rg45.version = 1u;
    e->c2v1.magic   = Z8_C2_VIDEO_MAGIC;
    e->c2v1.version = 1u;
    e->c2l3[0]      = 0x334C3243u;
    e->c2l3[1]      = 3u;
    e->p0ux.c0.magic = Z8_P0_UX_MBOX_MAGIC;
    e->p0ux.c0.abi_ver = 1u;
    e->p0dc.c0.magic = Z8_P0_DCF_CAP_MAGIC;
    e->p0dc.c0.ver   = 1u;
    strncpy(e->p0dc.dcf.path, "A:\\DCIM\\100NCZ_8\\DSC_9815.JPG", sizeof(e->p0dc.dcf.path) - 1);

    e->afb1[0] = 0x31424641u;
    e->bhaf[0] = 0x46414842u;
    e->hda1.magic = Z8_HDA_MAGIC;
    e->hda1.version = 1u;
    e->hda1.struct_bytes = 256u;
    e->fpt1.magic = Z8_PHOTO_PERF_MAGIC;
    e->fpt1.version = 1u;
    e->fpt1.struct_bytes = 256u;
    e->sq_state.magic = EXT_SQ_CFG_MAGIC;
    e->fp_state.magic = 0x3150465Au;
    e->fp_state.sim_thresh_q15 = 15073; /* ~0.46 */
    e->fp_state.margin_q15 = 1638;      /* ~0.05 */
    e->fp_state.confirm_frames = 3u;
    e->fp_state.hold_frames = 15u;

    e->ai_ui.magic        = 0x3155415Au;
    e->ai_ui.af_master_on = 1u;
    e->ai_ui.af_preset    = 2u;

    e->fpf2.magic       = Z8_FP_F2_STATE_MAGIC;
    e->fpf2.active_bank = 1u; /* Bank B */
    e->fpf2.f2_btn_mask[1] = 0x0014u;
    e->fpf2.sync_count  = 5u;
    e->fpf2.heal_count  = 2u;

    e->slot3_telem[0] = Z8_AI_MAGIC_FACENP;

    e->c2_state  = 2u;
    e->c2_fw2    = 1u;
    e->c2_fault  = 0u;
    e->c2_mb[0]  = Z8_DSP_C2_MB_IDLE_W0;
    e->c2_mb[1]  = Z8_DSP_C2_MB_IDLE_W1;
    e->c2_mb[2]  = Z8_DSP_C2_MB_IDLE_W2;
    e->c2_mb[3]  = Z8_DSP_C2_MB_IDLE_W3;
    e->photo_vid  = 0u;
    e->subj_photo = Z8_SUBJ_MODE_PEOPLE;
    e->af_area    = 0x8011u;
    e->focus_mode = 2u; /* AF-C */
    e->pic_review = 1u;
    e->c64_photo_pc = 12u;
    e->af_in_focus = 1u;

    e->fx_wd.magic = V71R7_ANCHOR_MAGIC;

    e->ops.ctx                 = e;
    e->ops.now_us              = cb_now_us;
    e->ops.read_core           = cb_core;
    e->ops.active_drive        = cb_drv;
    e->ops.read_build_id       = cb_bid;
    e->ops.heap_alloc          = cb_alloc;
    e->ops.dly_ms              = cb_dly_ms;
    e->ops.requeue_face_models = cb_requeue;
    e->ops.card_mkdir          = cb_mkdir;
    e->ops.card_open           = cb_open;
    e->ops.card_read           = cb_read;
    e->ops.card_write          = cb_write;
    e->ops.card_close          = cb_close;
    e->ops.card_remove         = cb_remove;
    e->ops.card_rename         = cb_rename;
    e->ops.card_phys_open      = cb_phys_open;
    e->ops.card_phys_dir_exists= cb_phys_dir_exists;
    e->ops.ecfg_fill           = cb_ecfg_fill;
    e->ops.anchor              = &e->anchor;
    e->ops.nf_ctrl             = &e->nf_ctrl;
    e->ops.csl1                = e->csl1;
    e->ops.stby_words          = e->stby_words;
    e->ops.hub                 = &e->hub;
    e->ops.ext_slots           = &e->ext_slots;
    e->ops.rg45                = &e->rg45;
    e->ops.ldr_meta            = &e->ldr_meta;
    e->ops.c2v1                = &e->c2v1;
    e->ops.c2l3                = e->c2l3;
    e->ops.p0ux                = &e->p0ux;
    e->ops.p0dc                = &e->p0dc;
    e->ops.afb1                = e->afb1;
    e->ops.bhaf                = e->bhaf;
    e->ops.hda1                = &e->hda1;
    e->ops.fpt1                = &e->fpt1;
    e->ops.sq_state            = &e->sq_state;
    e->ops.fp_state            = &e->fp_state;
    e->ops.ai_ui               = &e->ai_ui;
    e->ops.slot3_telem         = e->slot3_telem;
    e->ops.fx_ring             = e->fx_ring;
    e->ops.fx_head             = &e->fx_head;
    e->ops.fx_hb               = e->fx_hb;
    e->ops.fx_wd               = &e->fx_wd;
    e->ops.live_rt             = e->live_rt;
    e->ops.c2_state_ptr        = &e->c2_state;
    e->ops.c2_fw2_ptr          = &e->c2_fw2;
    e->ops.c2_fault_ptr        = &e->c2_fault;
    e->ops.c2_mb_ptr           = e->c2_mb;
    e->ops.photo_vid_ptr       = &e->photo_vid;
    e->ops.subj_photo_ptr      = &e->subj_photo;
    e->ops.subj_video_ptr      = &e->subj_video;
    e->ops.af_area_ptr         = &e->af_area;
    e->ops.phys_reg_a_ptr      = &e->phys_reg_a;
    e->ops.phys_reg_b_ptr      = &e->phys_reg_b;
    e->ops.fpf2                = &e->fpf2;
    e->ops.focus_mode_ptr      = &e->focus_mode;
    e->ops.pic_review_ptr      = &e->pic_review;
    e->ops.c64_photo_pc_ptr    = &e->c64_photo_pc;
    e->ops.c64_video_pc_ptr    = &e->c64_video_pc;
    e->ops.af_in_focus_ptr     = &e->af_in_focus;
    e->ops.usb_conn_ptr        = &e->usb_conn;
    e->ops.standby_kept_ptr    = &e->standby_kept;
    e->ops.pb_io_inflight_ptr  = &e->pb_io_inflight;
    e->pvtr.magic              = V71R7_PV_TELEM_MAGIC;
    e->pvtr.version            = V71R7_PV_TELEM_VER;
    e->pvtr.bytes              = (uint16_t)sizeof(V71r7PvTelem);
    e->ops.pvtr                = &e->pvtr;
    e->ops.asy1                = e->asy1;
    e->ops.m1b1                = e->m1b1;
    e->ops.ahd1                = e->ahd1;
    e->ops.fc2z                = e->fc2z;
    e->ops.ac2z                = e->ac2z;
    e->ops.zrb1                = e->zrb1;
    e->ops.zsp1                = e->zsp1;
    e->ops.cvt1                = e->cvt1;
    e->ops.b1l4_mbox           = e->b1l4_mbox;
    e->ops.b1l4_telem          = e->b1l4_telem;
    e->ops.osb1                = e->osb1;
    e->ops.pln1                = e->pln1;

    z8_diag_set_host_ops(&e->ops);
    z8_diag_init_early();
    if (auto_boot) {
        z8_diag_on_boot_card_ready(e->active_drv, e->now_us);
    }
}

static void env_init(GenEnv *e, const char *base_dir, const char *scenario) {
    env_init_ex(e, base_dir, scenario, 1);
}

static void save_expected_shortcode(GenEnv *e) {
    char sc[64];
    z8_diag_format_shortcode(sc, sizeof(sc), e->now_us);
    char p[768];
    snprintf(p, sizeof(p), "%s/expected_shortcode.txt", e->root_dir);
    FILE *fp = fopen(p, "w");
    assert(fp != NULL);
    fputs(sc, fp);
    fclose(fp);
}

static void fill_enr_detail(GenEnv *e, Z8DiagEnrDetail *d, uint32_t req_seq,
                            uint32_t ec, uint32_t sub, uint32_t ex0, uint32_t ex1) {
    memset(d, 0, sizeof(*d));
    d->request_seq           = req_seq;
    d->err_code              = ec;
    d->subcode               = sub;
    d->loader_state          = e->hub.loader_state;
    d->safe_rollback_latched = e->hub.safe_rollback_latched;
    d->c2_state              = e->c2_state;
    d->slot3_magic           = e->slot3_telem[0];
    d->route_reason          = e->hub.router_last_reason;
    d->extra0                = ex0;
    d->extra1                = ex1;
    d->extra2                = (uint32_t)e->c2_fw2 | ((uint32_t)e->c2_fault << 8) | (1u << 16);
    d->extra3                = e->hub.quiesce_busy_waits;
    Z8PbfDiag pd;
    memset(&pd, 0, sizeof(pd));
    pd.seq       = req_seq;
    pd.sharp     = 420u;
    pd.iod_q8    = 12800u;
    pd.yaw_q8    = 120;
    pd.roll_q8   = -45;
    pd.fail_code = (uint8_t)ec;
    pd.fail_stage= 8u;
    pd.eye_detail= 88u;
    pd.mean_y    = 132u;
    pd.face_px   = 180u;
    memcpy(d->pbf_diag, &pd, sizeof(pd));
}

static void emit_enr_fail(GenEnv *e, uint32_t req_seq, uint16_t ec, uint32_t sub,
                          uint32_t ex0, uint32_t ex1, int emit_origin) {
    Z8DiagEnrDetail d;
    fill_enr_detail(e, &d, req_seq, ec, sub, ex0, ex1);
    if (emit_origin) {
        e->now_us += 20000ULL;
        z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, ec, sub, &d, sizeof(d), 0);
    }
    e->now_us += 30000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, ec, sub, &d, sizeof(d));
    e->now_us += 15000ULL;
    z8_diag_worker_tick(e->active_drv, e->now_us);
    save_expected_shortcode(e);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *out_base = argv[1];
    GenEnv e;

    /* 1..11: All §5.2 Hypotheses */
    env_init(&e, out_base, "H1");
    z8_diag_on_standby_resume();
    z8_diag_on_standby_resume();
    e.c2_state = 0u;
    e.hub.router_last_reason = Z8_ROUTE_FALLBACK_VIDEO;
    e.now_us += 500000ULL;
    z8_diag_ev(Z8_DIAG_EV_ENR_START, 1u, 0u, 'A', Z8_SUBJ_MODE_PEOPLE);
    emit_enr_fail(&e, 101u, PBF_MODEL, 11u | (2u << 8), 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H2");
    e.c2_state = 2u;
    e.hub.rollback_total = 2u;
    e.hub.slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_ROLLED_BACK;
    e.hub.safe_rollback_latched = 0u;
    e.now_us += 200000ULL;
    z8_diag_ev(Z8_DIAG_EV_LDR_ROLLBACK, 1u, 1u, 0x0Eu, 2u);
    emit_enr_fail(&e, 102u, PBF_MODEL, 7u, 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H1_H2");
    e.c2_state = 0u;
    e.hub.rollback_total = 1u;
    e.hub.slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_ROLLED_BACK;
    e.hub.slots[Z8_AI_SLOT_FACE_A1A].state = Z8_AI_SLOT_EMPTY;
    e.hub.safe_rollback_latched = 0u;
    e.now_us += 200000ULL;
    emit_enr_fail(&e, 103u, PBF_MODEL, 7u, 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H3");
    e.c2_state = 2u;
    e.hub.router_last_reason = Z8_ROUTE_FALLBACK_BREAKER;
    e.hub.router_breaker_tripped = 1u;
    e.rg45.c2_quarantine_active = 1u;
    e.rg45.quarantine_trips = 3u;
    e.now_us += 200000ULL;
    emit_enr_fail(&e, 104u, PBF_MODEL, 11u | (6u << 8), 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H4");
    e.c2_state = 2u;
    e.nf_ctrl.active_drive = 1u;
    e.hub.drive_letter = 'B';
    e.hub.snap_reserved[4] = 'B';
    e.hub.slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_ERROR;
    e.hub.slots[Z8_AI_SLOT_FACENP].last_err = Z8_AI_ERR_OPEN_FAIL;
    strncpy(e.hub.cur_path, "B:\\FWEXT\\FACENP.BIN", sizeof(e.hub.cur_path) - 1);
    e.now_us += 200000ULL;
    z8_diag_ev(Z8_DIAG_EV_LDR_ERR, Z8_AI_SLOT_FACENP, Z8_AI_ERR_OPEN_FAIL, 'B', 0u);
    emit_enr_fail(&e, 105u, PBF_MODEL, 7u, 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H5");
    e.c2_state = 2u;
    e.hub.router_last_reason = Z8_ROUTE_FALLBACK_NO_MODEL;
    e.slot3_telem[0] = 0x4E42385Au; /* legacy Z8BN */
    e.slot3_telem[7] = 720000u;
    e.now_us += 200000ULL;
    emit_enr_fail(&e, 106u, PBF_MODEL, 11u | (5u << 8), 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H6");
    e.c2_state = 2u;
    e.hub.loader_state = Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK;
    e.hub.safe_rollback_latched = 1u;
    e.hub.quiesce_busy_waits = 42u;
    e.hub.slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_ROLLING_BACK;
    e.hub.slots[Z8_AI_SLOT_FACENP].rollback_pending = 1u;
    e.rg45.owner_lease[Z8_AI_OWN_CPU1_FACE] = 1u;
    e.now_us += 100000ULL;
    z8_diag_ev_ex(Z8_DIAG_EV_ENR_WAIT, 0u, 0u, Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK, 1u, 1u, 10u, 0u, 0u, 2u, 0u);
    e.now_us += 1000000ULL;
    z8_diag_ev_ex(Z8_DIAG_EV_ENR_WAIT, 1u, 0u, Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK, 1u, 1u, 42u, 0u, 0u, 2u, 0u);
    emit_enr_fail(&e, 107u, PBF_MODEL, 5u | (4u << 8), 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H7");
    e.c2_state = 2u;
    e.hub.loader_state = Z8_AI_LDR_IDLE;
    e.hub.safe_rollback_latched = 1u;
    e.hub.snap_reserved[3] = 0x0Eu;
    e.hub.slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_EMPTY;
    e.now_us += 200000ULL;
    emit_enr_fail(&e, 108u, PBF_MODEL, 6u | (0x0Eu << 8), 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "H8");
    e.c2_state = 2u;
    e.now_us += 200000ULL;
    emit_enr_fail(&e, 109u, PBF_MODEL, Z8_DIAG_PBF_SUB_VAULT_FAIL, 0u, 0u, 1);
    env_free(&e);

    env_init(&e, out_base, "M1");
    e.p0ux.c2.pb_face_count = 2u;
    e.p0ux.c2.pb_last_err   = PBF_MULTI_FACE;
    e.p0dc.c2.npu_latch_meta = (3u << Z8_P0_NPU_LATCH_MISS_SH);
    e.now_us += 200000ULL;
    emit_enr_fail(&e, 110u, PBF_MULTI_FACE, 0u, 2u, e.p0dc.c2.npu_latch_meta, 1);
    env_free(&e);

    env_init(&e, out_base, "M2");
    e.p0ux.c2.pb_face_count = 2u;
    e.p0ux.c2.pb_last_err   = PBF_MULTI_FACE;
    e.p0dc.c2.npu_latch_meta = Z8_P0_NPU_LATCH_VALID | Z8_P0_NPU_LATCH_HAS_EYES | (5u << Z8_P0_NPU_LATCH_GID_SH);
    e.now_us += 150000ULL;
    z8_diag_ev_ex(Z8_DIAG_EV_ENR_DETECT, 42u, 0u, 1620u | (1080u << 16), 1u | (2u << 16),
                  e.p0dc.c2.npu_latch_meta, 160u | (160u << 16), 132u | (132u << 16), 0u, 0u, 0u);
    emit_enr_fail(&e, 111u, PBF_MULTI_FACE, 0u, 2u, e.p0dc.c2.npu_latch_meta, 1);
    env_free(&e);

    /* 12. MIXED_CONTRADICT */
    env_init(&e, out_base, "MIXED_CONTRADICT");
    e.c2_state = 0u;
    e.hub.router_last_reason = Z8_ROUTE_FALLBACK_VIDEO;
    e.hub.router_breaker_tripped = 1u;
    e.rg45.c2_quarantine_active = 1u;
    e.slot3_telem[0] = 0x4E42385Au; /* legacy Z8BN */
    e.now_us += 200000ULL;
    emit_enr_fail(&e, 112u, PBF_MODEL, 11u | (2u << 8), 0u, 0u, 1);
    env_free(&e);

    /* 13. SESS_CLEAN */
    env_init(&e, out_base, "SESS_CLEAN");
    e.now_us += 500000ULL;
    z8_diag_pre_shutdown_flush();
    z8_diag_worker_tick(e.active_drv, e.now_us);
    env_free(&e);
    env_init(&e, out_base, "SESS_CLEAN");
    env_free(&e);

    /* 14. SESS_ABNORMAL (also triggers PREV_CRASH with LAST_OP.BIN!) */
    env_init(&e, out_base, "SESS_ABNORMAL");
    e.now_us += 42000000ULL;
    e.c2_state = 2u;
    e.hub.loader_state = Z8_AI_LDR_STREAMING;
    z8_diag_last_op_begin('A', Z8_DIAG_OP_FACE_START, 2u, 0x63u, 0x07u, e.now_us);
    /* Simulate hard freeze / battery pull: NO last_op_end, NO shutdown! */
    env_free(&e);
    /* Cold reboot: z8_diag_on_boot_card_ready() recovers OPEN SESS + LAST_OP.BIN -> emits TRIG_PREV_CRASH ERR_0.BIN */
    env_init(&e, out_base, "SESS_ABNORMAL");
    env_free(&e);

    /* 15. STALL_FXCRASH: real Phase 1.1 TRIG_STALL (6) + BRDC + EVB stall_detail + sibling FXCRASH.LOG */
    env_init(&e, out_base, "STALL_FXCRASH");
    e.fp_state.mode = 3u;
    e.hub.loader_state = Z8_AI_LDR_STREAMING;
    e.pb_io_inflight = 1u;
    e.now_us = 2000000ULL;
    z8_diag_breadcrumb(Z8_DIAG_LANE_PB_DECODE, 1u, 77u);
    z8_diag_breadcrumb(Z8_DIAG_LANE_FACE_CPU1, 3u, 77u);
    e.fx_head = 2u;
    e.fx_ring[0].tick = 24000ULL * 1500ULL;
    e.fx_ring[0].event = FX_Z8_FLIGHT_XM6_SUBMIT;
    e.fx_ring[0].core_flags = 2u;
    e.fx_ring[0].seq = 1u;
    e.fx_ring[0].a = 0x10u;
    e.fx_ring[1].tick = 24000ULL * 3500ULL;
    e.fx_ring[1].event = FX_Z8_FLIGHT_STALL;
    e.fx_ring[1].core_flags = 3u | FX_Z8_FLIGHT_DEADLINE;
    e.fx_ring[1].seq = 2u;
    e.fx_ring[1].a = 0x80u;
    e.fx_hb[FX_Z8_HB_WORKER].stage = FX_Z8_STAGE_WORKER_CARD_IO;
    e.fx_hb[FX_Z8_HB_WORKER].core = 3u;
    e.fx_hb[FX_Z8_HB_WORKER].enter_tick = (24000ULL * 1200ULL) | FX_Z8_HEARTBEAT_BUSY;
    e.fx_hb[FX_Z8_HB_WORKER].progress_tick = 24000ULL * 1250ULL;
    e.fx_wd.magic = V71R7_ANCHOR_MAGIC;
    e.fx_wd.stalled_slots = (1u << FX_Z8_HB_WORKER);
    e.fx_wd.dumps_written = 1u;
    e.fx_wd.last_dump_tick = 24000ULL * 3500ULL;

    /* Seed 1 Hz poller at t=2s, mutate HDA1 at t=3.2s, hit 6s PB_DECODE + 5s FACE/LOADER stall at t=9s */
    z8_diag_worker_tick(e.active_drv, e.now_us);
    e.now_us = 3200000ULL;
    e.hda1.last_error = Z8_HDA_ERR_XM6_HUNG;
    e.hda1.xm6_hung_quarantines = 1u;
    z8_diag_worker_tick(e.active_drv, e.now_us);
    e.now_us = 9000000ULL;
    z8_diag_worker_tick(e.active_drv, e.now_us);
    /* Second tick processes Z8_DIAG_FREQ_STALL queued by diag_check_stall -> emits TRIG_STALL (6) ERR_0.BIN */
    e.now_us = 9050000ULL;
    z8_diag_worker_tick(e.active_drv, e.now_us);
    {
        char lp[768];
        snprintf(lp, sizeof(lp), "%s/FWEXT/FXCRASH.LOG", e.root_dir);
        FILE *fp = fopen(lp, "w");
        assert(fp != NULL);
        fprintf(fp, "FXCRASH build=0x05BDE1A3 reason=HEARTBEAT_STALL stalled_slots=0x80\n");
        fprintf(fp, "hb[7] WORKER stage=WORKER_CARD_IO stalled_ms=2300\n");
        fclose(fp);
    }
    env_free(&e);

    /* 16. CARD_ECFG_NBOD: Dual-card misplacement + rich ECFG (0 PII canary) + NBOD */
    env_init_ex(&e, out_base, "CARD_ECFG_NBOD", 0);
    e.separate_phys_roots = 1;
    e.phys_reg_a = 2u; /* A present */
    e.phys_reg_b = 0u; /* B present (bit0 == 0!) */
    e.fill_rich_ecfg = 1;
    e.usb_conn = 1u;
    e.standby_kept = 1u;
    e.ai_ui.person_count = 4u;
    /* Plant secret PII name in Z8AiUiState.persons[0].name (must NEVER leak into ECFG!) */
    strncpy(e.ai_ui.persons[0].label, "SECRET_ALICE", sizeof(e.ai_ui.persons[0].label) - 1);
    {
        char p[768];
        /* Physical A: empty FWEXT, double-nested FWEXT/FWEXT, DCIM/FWEXT, mixed FENESTRA, root FACENP.BIN */
        snprintf(p, sizeof(p), "%s/phys_A/FWEXT/FWEXT", e.root_dir); mkdir_p(p);
        snprintf(p, sizeof(p), "%s/phys_A/DCIM/FWEXT", e.root_dir); mkdir_p(p);
        snprintf(p, sizeof(p), "%s/phys_A/FENESTRA", e.root_dir); mkdir_p(p);
        snprintf(p, sizeof(p), "%s/phys_A/FACENP.BIN", e.root_dir); touch_file(p);
        /* Physical B: real face models inside FWEXT */
        snprintf(p, sizeof(p), "%s/phys_B/FWEXT/FACENP.BIN", e.root_dir); touch_file(p);
        snprintf(p, sizeof(p), "%s/phys_B/FWEXT/LAND5MDL.BIN", e.root_dir); touch_file(p);
        snprintf(p, sizeof(p), "%s/phys_B/FWEXT/FACEMDL_A1A.BIN", e.root_dir); touch_file(p);
    }
    z8_diag_on_boot_card_ready(e.active_drv, e.now_us);
    e.hub.slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_ERROR;
    e.hub.slots[Z8_AI_SLOT_FACENP].last_err = Z8_AI_ERR_OPEN_FAIL;
    emit_enr_fail(&e, 201u, PBF_MODEL, 7u, 0u, 0u, 1);
    env_free(&e);

    /* 17. MFBX_PBF22: 'MFBX' det_snap + PBF_SAVE 24 + PBF_Q_VERIFY + PBF_DUP + PBF_BUSY + new HEAL_* */
    env_init(&e, out_base, "MFBX_PBF22");
    e.now_us += 100000ULL;
    z8_diag_ev(Z8_DIAG_EV_HEAL_STBY_PAUSE, Z8_AI_LDR_STREAMING, 1u, 0x0Eu, 0u);
    z8_diag_ev(Z8_DIAG_EV_HEAL_CARD_FALLBACK, 0u, 'A', 'B', 2u);
    z8_diag_ev(Z8_DIAG_EV_HEAL_HAAR_FP, 301u, 1u, 2u, 1u);

    /* Record PBF_SAVE subcode 24 (VALID_MISMATCH person slot 3) */
    e.p0ux.c1.reserved[0] = Z8_DIAG_PBF_SUB_SAVE_VALID_MISMATCH | (3u << 8);
    z8_diag_on_pbf_origin(301u, PBF_SAVE, NULL, PBJ_COMMIT, 0u);

    /* Record PBF_Q_VERIFY eye consistency (disp=31%, ratio=145%, dmax=42) */
    e.p0ux.c1.reserved[0] = 0u;
    e.p0ux.c1.reserved[1] = 31u | (145u << 8) | (42u << 18);
    z8_diag_on_pbf_origin(302u, PBF_Q_VERIFY, NULL, PBJ_RUN, 0u);

    /* Record PBF_DUP (VIP#3, fn_sim=0.75=24576, a1a_sim=0.625=20480) */
    e.p0ux.c1.reserved[2] = 3u;
    e.p0ux.c1.reserved[3] = 24576u | (20480u << 16);
    z8_diag_on_pbf_origin(303u, PBF_DUP, NULL, PBJ_RUN, 0u);

    /* Record PBF_BUSY (stuck in PBJ_RUN=3) */
    z8_diag_on_pbf_fail_det(304u, PBF_BUSY, 0u, NULL, 0u, 0u, NULL, 0u, 1u, PBJ_RUN, 0);

    /* Final triggering fail: PBF_MULTI_FACE with real 'MFBX' boxes via shoot_det + on_dir_err_det */
    e.p0ux.c2.pb_face_count = 2u;
    e.p0dc.c2.npu_latch_meta = Z8_P0_NPU_LATCH_VALID | Z8_P0_NPU_LATCH_HAS_EYES | (2u << Z8_P0_NPU_LATCH_GID_SH);
    Z8PbfBox raw_boxes[3] = {
        { 120, 140, 180, 180 },
        { 460, 150, 128, 128 },
        { 0, 0, 0, 0 }
    };
    Z8PbfBox latched = { 125, 145, 175, 175 };
    z8_diag_record_shoot_det(305u, 1u, 2u, 1u, 1u, raw_boxes, 2u);
    e.now_us += 20000ULL;
    z8_diag_on_dir_err_det(305u, PBF_MULTI_FACE, Z8_DIAG_DET_SUB_INTRUSION_OUTER,
                           2u, 1620u, 1080u, 1u, 1u, &latched, raw_boxes, 2u);
    e.now_us += 20000ULL;
    z8_diag_worker_tick(e.active_drv, e.now_us);
    save_expected_shortcode(&e);
    env_free(&e);

    /* 18. PVTR_TEAR: HDF=Off, Grain=Off, LivePhoto=Off, LUT=Off preview jelly + scanout wrap */
    env_init(&e, out_base, "PVTR_TEAR");
    z8_diag_worker_tick(e.active_drv, e.now_us); /* seed 1 Hz PVTR baseline */
    e.pvtr.isp_frames_total       = 960u;
    e.pvtr.vsync_frames_total     = 480u;
    e.pvtr.isp_last_dt_us         = 8333u;
    e.pvtr.isp_min_dt_us          = 8100u;
    e.pvtr.isp_max_dt_us          = 58400u;
    e.pvtr.isp_120hz_frames       = 950u;
    e.pvtr.isp_gap_25ms_cnt       = 1u;
    e.pvtr.isp_gap_40ms_cnt       = 2u;
    e.pvtr.vsync_last_dt_us       = 16667u;
    e.pvtr.vsync_max_dt_us        = 33400u;
    e.pvtr.vsync_gap_25ms_cnt     = 1u;
    e.pvtr.stock_scan_wrap_cnt    = 3u;
    e.pvtr.disp_mid_vsync_flip_cnt= 1u;
    e.pvtr.max_scan_ring_dist     = 6u;
    e.pvtr.pool0_nbufs_seen       = 6u;
    /* LCD(0), L0=0, LUT=0, LP=0, 120Hz=1, HDF=0, Grain=0, C2=M1U480(2), fp_mode=1, ho_busy=1, ho_defers=1 */
    e.pvtr.last_state_pack        = (0u) | (1u << 7u) | ((2u | (1u << 2u) | (1u << 4u) | (1u << 5u)) << 24u);
    e.pvtr.last_anom_uptime_ms    = 2050u;
    e.pvtr.last_anom_kind         = V71R7_PV_ANOM_STOCK_SCAN_WRAP;
    e.now_us += 1200000ULL;
    z8_diag_worker_tick(e.active_drv, e.now_us); /* emits EV_PV_SCAN_OVERLAP (WARN) */
    e.now_us += 10500000ULL;
    z8_diag_worker_tick(e.active_drv, e.now_us); /* 10s idle -> auto-flushes ERR_0.BIN (TRIG_WARN) */
    env_free(&e);

    /* 19. AF_DUAL_STRATEGY: Full AFDM + AFST + C2L3 + EV_AF_DUAL_ERR E2E verification */
    env_init(&e, out_base, "AF_DUAL_STRATEGY");
    e.subj_photo = Z8_SUBJ_MODE_BIRD;
    /* Populate C2L3 coordinator + handoff telemetry */
    e.c2l3[2]  = 2u;     /* active_model = BIRD_C2 (2) */
    e.c2l3[49] = 0x12u;  /* +0xC4 handoff_state: owner=2 (ACTIVE_WORKER) | stock_wait=1 */
    e.c2l3[56] = 4u;     /* +0xE0 tear_skips */
    e.c2l3[61] = 720u;   /* +0xF4 active_ticks_ok */
    e.c2l3[62] = 360u;   /* +0xF8 stock_coalesced */
    e.c2l3[63] = 2u;     /* +0xFC handoff_defers */
    /* Populate ASY1 ('ASY1' @ +0x00, ver=1 @ +0x04) — clean initial baseline before error delta */
    buf_wr32(e.asy1, 0x00, 0x31595341u);
    buf_wr32(e.asy1, 0x04, 1u);
    buf_wr32(e.asy1, 0x0C, 900u);  /* ppl_b1_hook_calls */
    buf_wr32(e.asy1, 0x14, 320u);  /* ppl_fc2z_b1_entries */
    buf_wr32(e.asy1, 0x18, 300u);  /* ppl_fc2z_b1_mbox_valid */
    buf_wr32(e.asy1, 0x20, 6u);    /* bird_stale_drops */
    buf_wr32(e.asy1, 0x24, 3u);    /* bird_eye_fallbacks */
    buf_wr32(e.asy1, 0x28, 9u);    /* bird_strict_eye_vetoes */
    buf_wr32(e.asy1, 0x2C, 420u);  /* bird_real_nn_frames */
    buf_wr32(e.asy1, 0x30, 18u);   /* bird_pred_hold_frames */
    buf_wr32(e.asy1, 0x34, 4u);    /* bird_load_shed_skips */
    buf_wr32(e.asy1, 0x38, 17400u);/* bird_ewma_total_us */
    buf_wr32(e.asy1, 0x3C, 260u);  /* bird_b1_real_nn_applied */
    buf_wr32(e.asy1, 0x48, 5u);    /* bird_subj_confirm_vetoes */
    buf_wr32(e.asy1, 0x58, 0x11223344u); /* bird_b1_last_meta */
    buf_wr32(e.asy1, 0x5C, 820u | (915u << 16)); /* bird_b1_last_confs */
    buf_wr32(e.asy1, 0x70, 5u);    /* ppl_over_33ms_frames */
    buf_wr32(e.asy1, 0x9C, 23800u);/* ppl_ewma_tick_us */
    buf_wr32(e.asy1, 0xA0, 2u);    /* ppl_competing_strict_cnt */
    buf_wr32(e.asy1, 0xA8, 7u);    /* ppl_fc2z_b1_rescues */
    buf_wr32(e.asy1, 0xAC, 31u);   /* ppl_fc2z_b1_eye_refines */
    buf_wr32(e.asy1, 0xB0, 4u);    /* ppl_fc2z_b1_geom_rejects */
    buf_wr32(e.asy1, 0xB4, 280u);  /* ppl_fc2z_b1_subj_matched */
    buf_wr32(e.asy1, 0xBC, 10u | (12u << 8) | (8u << 16) | (15u << 24)); /* drop_packed */
    buf_wr32(e.asy1, 0xC0, 110u);  /* auto_hd_frames_ok */
    buf_wr32(e.asy1, 0xC8, 1600u); /* auto_hd_last_dec_us */
    buf_wr32(e.asy1, 0xCC, 3200u); /* auto_hd_last_crop_us */
    buf_wr32(e.asy1, 0xD4, 2u);    /* auto_hd_last_ani_counts (std=2) */
    buf_wr32(e.asy1, 0xD8, 3u);    /* auto_hd_last_veh_counts (std=3) */
    buf_wr32(e.asy1, 0xE4, 3u);    /* auto_hd_stale_drops */
    buf_wr32(e.asy1, 0xE8, 11800u);/* auto_hd_last_infer_us */
    buf_wr32(e.asy1, 0xF0, 4u);    /* auto_hd_tear_skips */
    /* Populate M1B1 ('M1B1', ver=3) */
    buf_wr32(e.m1b1, 0x00, 0x3142314Du);
    buf_wr32(e.m1b1, 0x04, 3u);
    buf_wr32(e.m1b1, 0x08, 1u);    /* active */
    buf_wr32(e.m1b1, 0x10, 1u);    /* slot29_done */
    buf_wr32(e.m1b1, 0x14, 1u);    /* load_attempted */
    buf_wr32(e.m1b1, 0x20, 110u);  /* frames_ok */
    buf_wr32(e.m1b1, 0x80, 4u);    /* diag_stage_req */
    buf_wr32(e.m1b1, 0xB4, 1u);    /* qdata_clobbered */
    buf_wr32(e.m1b1, 0xBC, 0x05u); /* req_parse_flags */
    /* Populate AHD1 ('AHD1', ver=1) */
    buf_wr32(e.ahd1, 0x00, 0x31444841u);
    buf_wr32(e.ahd1, 0x04, 1u);
    buf_wr32(e.ahd1, 0x08, 1u);    /* write_idx */
    buf_wr32(e.ahd1, 0x0C, 1u);    /* total_frames */
    buf_wr32(e.ahd1, 0x10, 2u);    /* spikes_gt20ms */
    buf_wr32(e.ahd1, 0x14, 1u);    /* l0_fallback_cnt */
    buf_wr32(e.ahd1, 0x48, 3200u); /* entries[0].crop_total_us */
    buf_wr32(e.ahd1, 0x60, 11800u);/* entries[0].infer_us */
    buf_wr32(e.ahd1, 0x64, 1600u); /* entries[0].dec_us */
    buf_wr32(e.ahd1, 0x68, 16600u);/* entries[0].e2e_us */
    buf_wr16(e.ahd1, 0x70, 2u);    /* entries[0].ani_std */
    buf_wr16(e.ahd1, 0x74, 3u);    /* entries[0].veh_std */
    /* Populate FC2Z ('FC2Z', ver=1) */
    buf_wr32(e.fc2z, 0x00, 0x5A324346u);
    buf_wr32(e.fc2z, 0x04, 1u);
    buf_wr32(e.fc2z, 0x08, 1u);
    buf_wr32(e.fc2z, 0x0C, 1u);
    buf_wr32(e.fc2z, 0x80, 2u);    /* mbox.seq (even) */
    buf_wr8(e.fc2z,  0x88, 1u);    /* mbox.active */
    buf_wr8(e.fc2z,  0x8A, 2u);    /* mbox.person_count */
    buf_wr16(e.fc2z, 0x8C, 512u);  /* mbox.zoom_q8 (2.00x) */
    /* Populate AC2Z ('AC2Z', ver=1) */
    buf_wr32(e.ac2z, 0x00, 0x5A324341u);
    buf_wr32(e.ac2z, 0x04, 1u);
    buf_wr32(e.ac2z, 0x08, 1u);    /* enabled */
    buf_wr32(e.ac2z, 0x0C, 1u);    /* active */
    buf_wr32(e.ac2z, 0x10, 1u);    /* bundle_ready */
    buf_wr32(e.ac2z, 0x28, 2700u); /* last_crop_us */
    buf_wr32(e.ac2z, 0x2C, 10900u);/* last_s36_us */
    buf_wr32(e.ac2z, 0x38, 88u);   /* s36_runs */
    buf_wr32(e.ac2z, 0x3C, 60u);   /* zoom_runs */
    buf_wr32(e.ac2z, 0x40, 28u);   /* patrol_1x_runs */
    buf_wr32(e.ac2z, 0x44, 75u);   /* slot31_publishes */
    buf_wr32(e.ac2z, 0x48, 34u);   /* b1_eye_refines */
    buf_wr32(e.ac2z, 0x4C, 9u);    /* b1_rescues */
    buf_wr32(e.ac2z, 0x50, 4u);    /* b1_geom_rejects */
    buf_wr8(e.ac2z,  0x5E, 2u);    /* miss_streak */
    buf_wr32(e.ac2z, 0x80, 2u);    /* mbox.seq (even) */
    buf_wr8(e.ac2z,  0x88, 1u);    /* mbox.active */
    buf_wr8(e.ac2z,  0x89, 2u);    /* mbox.trigger = NO_EYE_ZOOM */
    buf_wr8(e.ac2z,  0x8A, 2u);    /* mbox.animal_count */
    buf_wr8(e.ac2z,  0x8B, 1u);    /* mbox.sw1_active */
    buf_wr16(e.ac2z, 0x8C, 640u);  /* mbox.zoom_q8 (2.50x) */
    buf_wr16(e.ac2z, 0x9E, 910u);  /* mbox.animals[0].body_score */
    buf_wr16(e.ac2z, 0xA0, 840u);  /* mbox.animals[0].head_score */
    buf_wr16(e.ac2z, 0xA2, 790u);  /* mbox.animals[0].eye_score */
    /* Populate ZRB1 ('ZRB1', ver=1) */
    buf_wr32(e.zrb1, 0x00, 0x3142525Au);
    buf_wr32(e.zrb1, 0x04, 1u);
    buf_wr32(e.zrb1, 0x18, 1u);    /* veh_state = COMMITTED */
    buf_wr32(e.zrb1, 0x1C, 2u);    /* ani_state = REJECTED */
    buf_wr32(e.zrb1, 0x30, 8u);    /* last_err = CRC_MISMATCH */
    /* Populate ZSP1 ('ZSP1', ver=1) */
    buf_wr32(e.zsp1, 0x00, 0x3150535Au);
    buf_wr32(e.zsp1, 0x04, 1u);
    buf_wr32(e.zsp1, 0x08, 1u);    /* enabled */
    buf_wr32(e.zsp1, 0x0C, 1u);    /* profile = BIRD_ANIMAL */
    buf_wr32(e.zsp1, 0x10, 0xFFu); /* feature_mask */
    buf_wr32(e.zsp1, 0x14, 0x0Eu); /* flags */
    buf_wri32(e.zsp1, 0x40, 17);   /* active_gid */
    buf_wr32(e.zsp1, 0x54, 1u);    /* coast_active */
    buf_wri32(e.zsp1, 0x80, 6);    /* part_active_cat */
    buf_wr32(e.zsp1, 0xE0, 500u);  /* hook_calls */
    buf_wr32(e.zsp1, 0xE8, 1u);    /* bypass_manual */
    buf_wr32(e.zsp1, 0xEC, 3u);    /* bypass_vip */
    buf_wr32(e.zsp1, 0xF4, 95u);   /* sticky_holds */
    buf_wr32(e.zsp1, 0xF8, 14u);   /* decoy_blocks */
    buf_wr32(e.zsp1, 0xFC, 6u);    /* pan_switches */
    buf_wr32(e.zsp1, 0x100, 22u);  /* coast_holds */
    buf_wr32(e.zsp1, 0x104, 18u);  /* coast_reacqs */
    buf_wr32(e.zsp1, 0x10C, 30u);  /* part_stabilizations */
    buf_wr32(e.zsp1, 0x110, 8u);   /* promotions */
    buf_wri32(e.zsp1, 0x118, -1);  /* last_orig_primary_gid */
    buf_wri32(e.zsp1, 0x12C, 9);   /* active_depth_bin */
    buf_wr32(e.zsp1, 0x138, 11u);  /* depth_decoy_blocks */
    buf_wr32(e.zsp1, 0x13C, 5u);   /* adaptive_part_fast */
    buf_wr32(e.zsp1, 0x140, 12u);  /* adaptive_part_hold */
    buf_wr32(e.zsp1, 0x144, 9u);   /* b1_coast_handoffs */
    buf_wr32(e.zsp1, 0x148, 2u);   /* v2_schema */
    buf_wri16(e.zsp1, 0x168, -12); /* active_vz_q4 */
    buf_wr8(e.zsp1,  0x16A, 2u);   /* anat_pose_lock */
    buf_wr8(e.zsp1,  0x16B, 1u);   /* vip_kin_armed */
    buf_wr8(e.zsp1,  0x16C, 2u);   /* depth_spike_streak */
    buf_wr32(e.zsp1, 0x170, 4u);   /* cross_gid_db_reacqs */
    buf_wr32(e.zsp1, 0x174, 16u);  /* anat_lock_holds */
    buf_wr32(e.zsp1, 0x178, 7u);   /* af_area_acqs */
    /* Populate CVT1 ('CVT1', ver=1) — Birds mode with high S1 rejects & 0 AF-ON frames! */
    buf_wr32(e.cvt1, 0x00, 0x31545643u);
    buf_wr32(e.cvt1, 0x04, 1u);
    buf_wr32(e.cvt1, 0x08, 1u);    /* enabled */
    buf_wr32(e.cvt1, 0x0C, 0x10u); /* flags */
    buf_wr32(e.cvt1, 0x14, 240u);  /* s1_calls */
    buf_wr32(e.cvt1, 0x18, 25u);   /* s1_overrides */
    buf_wr32(e.cvt1, 0x1C, 60u);   /* s1_admits */
    buf_wr32(e.cvt1, 0x20, 180u);  /* s1_rejects */
    buf_wr32(e.cvt1, 0x24, 10u);   /* s1_delta_admits */
    buf_wr32(e.cvt1, 0x28, 2u);    /* s1_delta_rejects */
    buf_wr32(e.cvt1, 0x2C, 75u);   /* s2_calls */
    buf_wr32(e.cvt1, 0x30, 8u);    /* s2_overrides */
    buf_wr32(e.cvt1, 0x34, 55u);   /* s2_admits */
    buf_wr32(e.cvt1, 0x38, 20u);   /* s2_rejects */
    buf_wr32(e.cvt1, 0x3C, 4u);    /* s2_delta_admits */
    buf_wr32(e.cvt1, 0x40, 1u);    /* s2_delta_rejects */
    buf_wr32(e.cvt1, 0x44, 0x07u); /* active_rules_mask (3 bits) */
    buf_wr32(e.cvt1, 0x48, 0x1Fu); /* named_active_mask (5 bits) */
    buf_wr8(e.cvt1,  0x50, 5u);    /* last_subj_mode = BIRDS */
    buf_wr8(e.cvt1,  0x52, 0u);    /* last_birds_afon = 0 */
    buf_wr8(e.cvt1,  0x53, 1u);    /* last_state_176ad = 1 */
    buf_wr8(e.cvt1,  0x54, 1u);    /* last_s1_tbl */
    buf_wr8(e.cvt1,  0x55, 11u);   /* last_s1_part */
    buf_wri16(e.cvt1, 0x58, 800);  /* last_s1_stock_th */
    buf_wri16(e.cvt1, 0x5A, 720);  /* last_s1_eff_th */
    buf_wri16(e.cvt1, 0x5C, 745);  /* last_s1_score */
    buf_wr8(e.cvt1,  0x5E, 1u);    /* last_s1_is_track */
    buf_wr8(e.cvt1,  0x60, 6u);    /* last_s2_tbl */
    buf_wr8(e.cvt1,  0x61, 12u);   /* last_s2_part */
    buf_wri16(e.cvt1, 0x64, 800);  /* last_s2_stock_th */
    buf_wri16(e.cvt1, 0x66, 760);  /* last_s2_eff_th */
    buf_wri16(e.cvt1, 0x68, 775);  /* last_s2_score */
    buf_wr32(e.cvt1, 0x6C, 0u);    /* birds_afon_frames = 0 */
    /* Populate B1L4 mbox & telem */
    buf_wr32(e.b1l4_mbox, 0x00, 4u);          /* seq (even) */
    buf_wr32(e.b1l4_mbox, 0x04, 0x344C3142u); /* 'B1L4' */
    buf_wr32(e.b1l4_mbox, 0x08, 1234u);       /* frame_id */
    buf_wr8(e.b1l4_mbox,  0x0C, 0x2Fu);       /* valid|mutated|vetoed|same_grp|orig_slot=2 */
    buf_wr8(e.b1l4_mbox,  0x0D, 2u);          /* subj_type */
    buf_wr8(e.b1l4_mbox,  0x0E, 3u);          /* aux_code */
    buf_wr8(e.b1l4_mbox,  0x0F, 2u);          /* final_slot */
    buf_wr32(e.b1l4_telem, 0x00, 410u);       /* l4_hook_calls */
    buf_wr32(e.b1l4_telem, 0x04, 395u);       /* l4_sync_hits */
    buf_wr32(e.b1l4_telem, 0x08, 84u);        /* l4_eye_floor_hits */
    buf_wr32(e.b1l4_telem, 0x0C, 302u | (302u << 16)); /* last_sens_wh */
    /* Populate OSB1 ('OSB1') */
    buf_wr32(e.osb1, 0x00, 0x3142534Fu);
    buf_wri32(e.osb1, 0x10, -384); /* bias_x_q8 = -1.50 px */
    buf_wri32(e.osb1, 0x14, 256);  /* bias_y_q8 = +1.00 px */
    buf_wr32(e.osb1, 0x1C, 350u);  /* total_calls */
    buf_wr32(e.osb1, 0x24, 290u);  /* trk_corrections */
    /* Populate PLN1 ('PLN1') */
    buf_wr32(e.pln1, 0x00, 0x314E4C50u);
    buf_wr8(e.pln1,  0x24, 1u);           /* ref_kind = NOSE */
    buf_wr8(e.pln1,  0x25, 4u);           /* hold_ttl */
    buf_wr8(e.pln1,  0x26, (uint8_t)-1);  /* coh_dir = -1 */
    buf_wr8(e.pln1,  0x27, 6u);           /* coh_streak */
    buf_wr32(e.pln1, 0x28, 33u);          /* cockpit_refines */
    buf_wr32(e.pln1, 0x2C, 9u);           /* cockpit_holds */
    buf_wr32(e.pln1, 0x30, 15u);          /* whole_steers */
    /* Seed 1 Hz poller, then inject dual-model error delta so EV_AF_DUAL_ERR fires -> idle warn flush! */
    z8_diag_worker_tick(e.active_drv, e.now_us);
    buf_wr32(e.asy1, 0x44, 2u);     /* bird_c2_err_count = 2 */
    buf_wr32(e.asy1, 0x80, 1u);     /* ppl_c2_err_count = 1 */
    buf_wr32(e.asy1, 0x88, 0x03u);  /* ppl_bundle_mismatch_flags = 0x03 */
    buf_wr32(e.asy1, 0xC4, 1u);     /* auto_hd_frames_err = 1 */
    buf_wr32(e.m1b1, 0x18, 2u);     /* load_err = ABSENT(2) */
    buf_wr32(e.m1b1, 0x24, 1u);     /* frames_err = 1 */
    buf_wr32(e.ac2z, 0x54, 3u);     /* ac2z.last_err = 3 */
    e.now_us += 1200000ULL;
    z8_diag_worker_tick(e.active_drv, e.now_us); /* emits EV_AF_DUAL_ERR (WARN) */
    e.now_us += 10500000ULL;
    z8_diag_worker_tick(e.active_drv, e.now_us); /* 10s idle -> auto-flushes ERR_0.BIN (TRIG_WARN) */
    env_free(&e);

    return 0;
}
"""


@pytest.fixture(scope="module")
def c_fixtures() -> Dict[str, Path]:
    """Compile real z8_diag_d1.c with host fixture generator and emit binary dirs."""
    tmp = tempfile.TemporaryDirectory(prefix="z8_diag_e2e_")
    tmp_path = Path(tmp.name)
    gen_c = tmp_path / "gen_diag_fixtures.c"
    gen_bin = tmp_path / "gen_diag_fixtures"
    out_dir = tmp_path / "out"
    out_dir.mkdir()

    gen_c.write_text(C_FIXTURE_GENERATOR, encoding="utf-8")

    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    assert cc is not None, "C compiler (cc/clang/gcc) required for E2E ABI verification"

    include_dirs = [
        SRC_ROOT / "core/include",
        SRC_ROOT / "core/layer0",
        SRC_ROOT / "modules/ai-af",
        SRC_ROOT / "modules/ai-af/include",
        SRC_ROOT / "modules/face-priority",
        SRC_ROOT / "modules/face-priority/include",
        SRC_ROOT / "modules/face-priority/ui",
        SRC_ROOT / "modules/filmsim-hdf/src/include",
        SRC_ROOT / "modules/filmsim-hdf/src/photo",
        SRC_ROOT / "modules/filmsim-hdf/src/pipeline",
        SRC_ROOT / "modules/filmsim-hdf/src/hdf",
        SRC_ROOT / "modules/filmsim-hdf/src/zf_grain",
        SRC_ROOT / "modules/filmsim-hdf/src/xm6",
        SRC_ROOT / "modules/lut-3d/lut_core",
        SRC_ROOT / "modules/sq-video/src",
    ]
    cmd = [
        cc,
        "-std=c11",
        "-O1",
        "-g",
        "-Wall",
        "-Wextra",
        "-Wno-unused-function",
        "-Wno-unused-parameter",
        "-DZ8_DIAG_HOST_TEST=1",
        "-DV71R7_HOST_TEST=1",
        "-DZ8_AI_HUB_HOST_TEST=1",
        "-DZ8_FACEPRIO_HOST_TEST=1",
    ]
    for inc in include_dirs:
        cmd.append(f"-I{inc}")
    cmd.extend([
        str(gen_c),
        str(SRC_ROOT / "core/diag/z8_diag_d1.c"),
        "-o",
        str(gen_bin),
    ])

    comp = subprocess.run(cmd, capture_output=True, text=True)
    assert comp.returncode == 0, f"C compile failed:\n{comp.stderr}"

    run = subprocess.run([str(gen_bin), str(out_dir)], capture_output=True, text=True)
    assert run.returncode == 0, f"C fixture generator failed:\n{run.stderr}"

    mapping = {p.name: p for p in out_dir.iterdir() if p.is_dir()}
    yield mapping
    tmp.cleanup()


# =============================================================================
# 1. All 11 §5.2 Hypotheses — Real C-Emitted Binaries E2E Verification
# =============================================================================


@pytest.mark.parametrize(
    "scenario_dir,expected_hyp",
    [
        ("H1", "H1"),
        ("H2", "H2"),
        ("H1_H2", "H1+H2"),
        ("H3", "H3"),
        ("H4", "H4"),
        ("H5", "H5"),
        ("H6", "H6"),
        ("H7", "H7"),
        ("H8", "H8"),
        ("M1", "M1"),
        ("M2", "M2"),
    ],
)
def test_all_11_hypotheses_c_to_python_e2e(
    c_fixtures: Dict[str, Path], scenario_dir: str, expected_hyp: str
) -> None:
    scen = c_fixtures[scenario_dir]
    diag_dir = scen / "FWEXT" / "DIAG"
    expected_sc = (scen / "expected_shortcode.txt").read_text(encoding="utf-8").strip()

    report = dec.analyze_path(diag_dir)
    assert report["mode"] == "directory"
    assert len(report["incidents"]) == 1

    inc = report["incidents"][0]
    assert inc["integrity"]["ok"] is True, inc["integrity"]
    assert inc["integrity"]["crc_ok"] is True
    assert inc["header"]["fw_ver"].startswith(("04.71.d", "04.71.e"))
    assert inc["header"]["build_id"] == "0x05BDE1A3"
    assert inc["header"]["af_area_mode"] == 0x8011
    assert "Auto-Area" in inc["header"]["af_area_mode_name"]

    # Privacy compliance + P0DC path scrub + 24 TLVs (16 base + CARD/ECFG/NBOD/BRDC/PHRP/PVTR/AFDM/AFST)
    assert inc["privacy"]["ok"] is True, inc["privacy"]
    assert inc["tlvs"]["P0DC"]["dcf_path_stem"] == "DSC_9815"
    assert len(inc["tlv_order"]) == 24
    for new_tag in ("CARD", "ECFG", "NBOD", "BRDC", "PHRP", "PVTR", "AFDM", "AFST"):
        assert new_tag in inc["tlvs"]

    # Exact C <-> Python §4.7 short-code parity
    assert inc["expected_shortcode"] == expected_sc

    # Z8PbfDiag decoded from real C EVB Z8DiagEnrDetail
    evb_enr = [e for e in inc["evb"] if e["id"] == dec.EV_ENR_FAIL]
    assert len(evb_enr) == 1
    pd = evb_enr[0]["enr_detail"]["pbf_diag"]
    assert pd["sharp"] == 420
    assert pd["iod_px"] == 50.0
    assert pd["face_px"] == 180
    assert pd["mean_y"] == 132

    # 11-Hypothesis Root-Cause Classification
    cls = inc["classification"]
    assert len(cls["all_hypotheses"]) == 11
    best = cls["best_hypothesis"]
    assert best is not None
    assert best["id"] == expected_hyp, (
        f"Expected {expected_hyp}, got {best['id']} (score={best['score']}); "
        f"top3={[(h['id'], h['score'], h['matched']) for h in cls['all_hypotheses'][:3]]}"
    )
    assert best["matched"] is True
    assert len(best["supporting_evidence"]) >= 2

    txt = dec.format_text_report(report)
    assert expected_sc in txt
    assert "支持该结论的证据:" in txt
    assert "不支持该结论或需留意的反面证据:" in txt


# =============================================================================
# 2. Phase 1.1 CARD Dual-Card / Misplacement + ECFG (0-PII) + NBOD
# =============================================================================


def test_phase11_card_ecfg_nbod_and_zero_pii(c_fixtures: Dict[str, Path]) -> None:
    diag_dir = c_fixtures["CARD_ECFG_NBOD"] / "FWEXT" / "DIAG"
    raw_err = (diag_dir / "ERR_0.BIN").read_bytes()
    # Zero PII invariant: secret person name in Z8AiUiState MUST NEVER appear anywhere in ERR_0.BIN
    assert b"SECRET_ALICE" not in raw_err

    report = dec.analyze_path(diag_dir)
    inc = report["incidents"][0]
    assert inc["integrity"]["ok"] is True
    assert inc["privacy"]["ok"] is True

    # CARD TLV decoded accurately with all 4 automatic warnings
    card = inc["tlvs"]["CARD"]
    assert card["slot_a"]["phys_present"] is True
    assert card["slot_b"]["phys_present"] is True
    assert "FWEXT\\FWEXT" in card["slot_a"]["dirs"]
    assert "DCIM\\FWEXT" in card["slot_a"]["dirs"]
    assert "FACENP.BIN" in card["slot_a"]["misplaced_root_files"]
    assert "FACENP.BIN" in card["slot_b"]["fwext_files"]
    assert "LAND5MDL.BIN" in card["slot_b"]["fwext_files"]
    assert "FACEMDL_A1A.BIN" in card["slot_b"]["fwext_files"]

    warns = " | ".join(card["warnings"])
    assert "套娃目录" in warns
    assert "DCIM\\FWEXT" in warns
    assert "根目录散放" in warns
    assert "新旧目录" in warns
    assert "抢占了 B 卡" in warns

    # H4 automatically detected via CARD dual-card preemption + OPEN_FAIL!
    assert inc["classification"]["best_hypothesis"]["id"] == "H4"
    assert len(inc["classification"]["card_findings"]) >= 4

    # ECFG TLV decoded accurately
    ecfg = inc["tlvs"]["ECFG"]
    assert ecfg["fpf2"]["valid"] is True
    assert ecfg["fpf2"]["active_bank_name"] == "B"
    assert ecfg["fpf2"]["f2_btn_masks"]["B"] == "0x0014"
    assert ecfg["fpf2"]["heal_count"] == 2
    assert ecfg["face"]["person_count"] == 4
    assert ecfg["filmsim"]["film_style"] == 3
    assert ecfg["filmsim"]["hdf_level"] == 2
    assert ecfg["filmsim"]["zf_intensity"] == 4
    assert ecfg["lut"]["master_on"] is True
    assert ecfg["livephoto"]["requested"] is True

    # NBOD TLV decoded accurately
    nbod = inc["tlvs"]["NBOD"]
    assert nbod["focus_mode_name"] == "AF-C"
    assert nbod["af_area_photo"] == 0x8011
    assert "Auto-Area" in nbod["af_area_photo_name"]
    assert nbod["af_area_video"] == 0xFFFFFFFF
    assert nbod["picture_review"] == 1
    assert nbod["c64_photo_pc"] == 12
    assert nbod["af_in_focus"] is True
    assert nbod["usb_connected"] is True
    assert nbod["standby_kept"] is True


# =============================================================================
# 3. Hard-Freeze Reboot Post-Mortem (TRIG_PREV_CRASH + PCRS + LAST_OP.BIN)
# =============================================================================


def test_hard_freeze_prev_crash_pcrs_and_last_op(c_fixtures: Dict[str, Path]) -> None:
    diag_dir = c_fixtures["SESS_ABNORMAL"] / "FWEXT" / "DIAG"
    report = dec.analyze_path(diag_dir)

    # Standalone LAST_OP.BIN discovered & parsed
    assert report["last_op"] is not None
    assert report["last_op"]["valid"] is True
    assert report["last_op"]["op_name"] == "FACE_START"
    assert report["last_op"]["in_progress"] == 1
    assert any("LAST_OP.BIN" in w for w in report["warnings"])

    # Automatic TRIG_PREV_CRASH (5) ERR_0.BIN emitted on cold reboot
    assert len(report["incidents"]) == 1
    inc = report["incidents"][0]
    assert inc["integrity"]["ok"] is True
    assert inc["header"]["trigger_kind"] == dec.TRIG_PREV_CRASH
    assert len(inc["tlv_order"]) == 25
    assert "PCRS" in inc["tlvs"]
    assert "PHRP" in inc["tlvs"]
    assert "PVTR" in inc["tlvs"]
    assert "AFDM" in inc["tlvs"]
    assert "AFST" in inc["tlvs"]

    pcrs = inc["tlvs"]["PCRS"]
    assert pcrs["prev_sess"]["valid"] is True
    assert pcrs["prev_sess"]["boot_seq"] == 1
    assert pcrs["prev_sess"]["state_name"] == "OPEN"
    assert pcrs["last_op"]["valid"] is True
    assert pcrs["last_op"]["op_name"] == "FACE_START"
    assert pcrs["last_op"]["stage"] == 2
    assert pcrs["last_op"]["in_progress"] == 1
    assert pcrs["last_op"]["loader_state_name"] == "STREAMING"

    cpm = inc["classification"]["crash_postmortem"]
    assert cpm is not None
    assert cpm["crash_kind"] == "HARD_FREEZE_IN_FLIGHT_OP"
    assert "FACE_START" in cpm["summary"]

    # Single LAST_OP.BIN CLI mode
    single_lop = dec.analyze_path(diag_dir / "LAST_OP.BIN")
    assert single_lop["mode"] == "single_last_op"
    assert single_lop["last_op"]["op_name"] == "FACE_START"


# =============================================================================
# 4. TRIG_STALL (6) + BRDC 6-Lane Breadcrumbs + Sibling FXCRASH.LOG
# =============================================================================


def test_trig_stall_brdc_and_sibling_fxcrash(c_fixtures: Dict[str, Path]) -> None:
    fwext_dir = c_fixtures["STALL_FXCRASH"] / "FWEXT"
    report = dec.analyze_path(fwext_dir)

    fxl = report["fxcrash_log"]
    assert fxl is not None
    assert fxl["build"] == "0x05BDE1A3"
    assert fxl["reason"] == "HEARTBEAT_STALL"
    assert fxl["stalled_slots"] == "0x80"

    # Both FXCRASH dumps_written delta (16 B EVB) and heartbeat-driven diag_check_stall (32 B EVB) fire TRIG_STALL
    assert len(report["incidents"]) == 2
    inc_c2 = report["incidents"][0]
    inc = report["incidents"][1]
    assert inc_c2["integrity"]["ok"] is True
    assert inc_c2["header"]["trigger_kind"] == dec.TRIG_STALL
    assert inc_c2["evb"][0]["name"] == "STALL_CORE2"
    assert inc_c2["evb"][0]["stall_detail"]["kind"] == "fxcrash_dump_delta"
    assert inc_c2["evb"][0]["stall_detail"]["dumps_written"] == 1
    assert inc_c2["evb"][0]["stall_detail"]["stalled_slot_names"] == ["WORKER"]

    assert inc["integrity"]["ok"] is True
    assert inc["header"]["trigger_kind"] == dec.TRIG_STALL

    # Embedded FXCRASH decoded
    fx = inc["fxcrash"]
    assert len(fx["records"]) == 2
    assert fx["records"][1]["name"] == "STALL"
    assert fx["heartbeats"][7]["busy"] is True
    assert fx["watchdog"]["stalled_slot_names"] == ["WORKER"]

    # BRDC 6-lane breadcrumbs decoded with stuck duration
    brdc = inc["tlvs"]["BRDC"]
    assert len(brdc["lanes"]) == 6
    pb_lane = brdc["lanes"][5]
    assert pb_lane["lane"] == "PB_DECODE"
    assert pb_lane["stage_name"] == "SHOOT_DIRECT_DECODE"
    assert pb_lane["arg0"] == 77
    assert pb_lane["age_ms"] >= 6000
    face_lane = brdc["lanes"][1]
    assert face_lane["lane"] == "FACE_CPU1"
    assert face_lane["stage_name"] == "PBJ_RUN"

    # EVB stall_detail records decoded (16B direct + 32B heartbeat-driven)
    evb_stalls = [e for e in inc["evb"] if e["id"] in dec.STALL_EVENT_IDS]
    assert len(evb_stalls) >= 4
    stall_names = {e["name"] for e in evb_stalls}
    assert {"STALL_CORE2", "STALL_FACE", "STALL_LOADER", "STALL_PB_DECODE"} <= stall_names
    pb_evb = [e for e in evb_stalls if e["name"] == "STALL_PB_DECODE"][0]
    assert pb_evb["stall_detail"]["lane"] == "PB_DECODE"
    assert pb_evb["stall_detail"]["lane_stage_name"] == "SHOOT_DIRECT_DECODE"

    # Hang diagnosis populated
    hdiag = inc["classification"]["hang_diagnosis"]
    assert hdiag is not None
    assert hdiag["detected"] is True
    assert "STALL_PB_DECODE" in hdiag["stalled_subsystems"]
    assert "STALL_CORE2" in hdiag["stalled_subsystems"]

    txt = dec.format_text_report(report)
    assert "运行期卡死诊断" in txt
    assert "PB_DECODE=SHOOT_DIRECT_DECODE" in txt


# =============================================================================
# 5. 'MFBX' Candidate Boxes + PBF_SAVE 21..26 + PBF_Q_VERIFY + PBF_DUP + PBF_BUSY + New HEAL_*
# =============================================================================


def test_mfbx_and_all_22_pbf_failure_details(c_fixtures: Dict[str, Path]) -> None:
    scen = c_fixtures["MFBX_PBF22"]
    diag_dir = scen / "FWEXT" / "DIAG"
    expected_sc = (scen / "expected_shortcode.txt").read_text(encoding="utf-8").strip()

    report = dec.analyze_path(diag_dir)
    inc = report["incidents"][0]
    assert inc["integrity"]["ok"] is True
    assert inc["expected_shortcode"] == expected_sc

    # New Phase 1.1 HEAL_* events in EVA
    eva_names = {e["name"] for e in inc["eva"]}
    assert {"HEAL_STBY_PAUSE", "HEAL_CARD_FALLBACK", "HEAL_HAAR_FP"} <= eva_names

    # All 5 EVB records decoded with specialized sub-details
    by_ec = {e["err_code"]: e for e in inc["evb"]}
    assert dec.PBF_SAVE in by_ec
    assert by_ec[dec.PBF_SAVE]["subcode"]["sub_lo"] == 24
    assert "VALID_MISMATCH" in by_ec[dec.PBF_SAVE]["subcode"]["name"]
    assert by_ec[dec.PBF_SAVE]["subcode"]["extra"]["mismatch_person_slot"] == 3

    assert dec.PBF_Q_VERIFY in by_ec
    evy = by_ec[dec.PBF_Q_VERIFY]["enr_detail"]["eye_verify"]
    assert evy == {"disp_pct": 31, "ratio_pct": 145, "dmax_e": 42}

    assert dec.PBF_DUP in by_ec
    dm = by_ec[dec.PBF_DUP]["enr_detail"]["dup_match"]
    assert dm["dup_person"] == 3
    assert dm["facenp_sim_q15"] == 24576
    assert dm["a1a_sim_q15"] == 20480

    assert dec.PBF_BUSY in by_ec
    assert by_ec[dec.PBF_BUSY]["enr_detail"]["busy_timeout"]["stuck_job_name"] == "PBJ_RUN"

    assert dec.PBF_MULTI_FACE in by_ec
    det = by_ec[dec.PBF_MULTI_FACE]["enr_detail"]
    assert det["pbf_diag_kind"] == "MFBX"
    ds = det["det_snap"]
    assert ds["magic"] == "MFBX"
    assert ds["sub_reason"] == 3
    assert "INTRUSION_OUTER" in ds["sub_reason_name"]
    assert ds["npu_n"] == 1 and ds["cpu_n"] == 2 and ds["filtered_fp_n"] == 1
    assert ds["img_w"] == 1620 and ds["img_h"] == 1080
    assert ds["latched_box"] == {"x": 125, "y": 145, "w": 175, "h": 175}
    assert ds["boxes"][1] == {"x": 460, "y": 150, "w": 128, "h": 128}

    # Classified cleanly as M2 using MFBX box >= 108x108!
    assert inc["classification"]["best_hypothesis"]["id"] == "M2"
    assert any("MFBX" in s for s in inc["classification"]["best_hypothesis"]["supporting_evidence"])


# =============================================================================
# 6. Real QEMU 11.1.1 Sample Artifacts Verification (build_id = 0x05bde1a3)
# =============================================================================


def test_real_qemu_sample_artifacts() -> None:
    err0_path = QEMU_SAMPLE_DIR / "ERR_0.BIN"
    prev_path = QEMU_SAMPLE_DIR / "ERR_PREV_CRASH.BIN"
    sess_path = QEMU_SAMPLE_DIR / "SESS_0.BIN"
    if not (err0_path.is_file() and prev_path.is_file() and sess_path.is_file()):
        pytest.skip("optional QEMU sample artifacts not present in public repo")

    # SESS_0.BIN
    srep = dec.analyze_path(sess_path)
    assert srep["sessions"]["active"]["valid"] is True
    assert srep["sessions"]["active"]["build_id"] == "0x05BDE1A3"

    # ERR_0.BIN (20 TLVs)
    r0 = dec.analyze_path(err0_path)
    inc0 = r0["incidents"][0]
    assert inc0["integrity"]["ok"] is True
    assert inc0["privacy"]["ok"] is True
    assert inc0["header"]["build_id"] == "0x05BDE1A3"
    assert inc0["header"]["trigger_kind"] == dec.TRIG_ERR
    assert len(inc0["tlv_order"]) == 20
    assert inc0["expected_shortcode"] == "E06.0B R2 C2:0 S3:Z8NP W0 SAVED"
    assert inc0["classification"]["best_hypothesis"]["id"] == "H1"
    assert inc0["tlvs"]["CARD"]["slot_a"]["phys_present"] is True

    # ERR_PREV_CRASH.BIN (21 TLVs incl. PCRS)
    rp = dec.analyze_path(prev_path)
    incp = rp["incidents"][0]
    assert incp["integrity"]["ok"] is True
    assert incp["privacy"]["ok"] is True
    assert incp["header"]["build_id"] == "0x05BDE1A3"
    assert incp["header"]["trigger_kind"] == dec.TRIG_PREV_CRASH
    assert len(incp["tlv_order"]) == 21
    assert "PCRS" in incp["tlvs"]
    assert incp["tlvs"]["PCRS"]["prev_sess"]["boot_seq"] == 7
    assert incp["tlvs"]["PCRS"]["last_op"]["op_name"] == "FACE_START"
    assert incp["tlvs"]["PCRS"]["last_op"]["in_progress"] == 1
    assert incp["classification"]["crash_postmortem"]["crash_kind"] == "HARD_FREEZE_IN_FLIGHT_OP"


# =============================================================================
# 7. Corrupt CRC32, Alternating Sessions, Mixed Signals, Privacy, CLI & Rotation
# =============================================================================


def test_corrupt_err_crc32_detection(c_fixtures: Dict[str, Path], tmp_path: Path) -> None:
    src_err = c_fixtures["H1"] / "FWEXT" / "DIAG" / "ERR_0.BIN"
    corrupt_err = tmp_path / "ERR_0.BIN"
    raw = bytearray(src_err.read_bytes())
    raw[0x28] ^= 0x55
    corrupt_err.write_bytes(bytes(raw))

    report = dec.analyze_path(corrupt_err)
    inc = report["incidents"][0]
    assert inc["integrity"]["ok"] is False
    assert inc["integrity"]["crc_ok"] is False
    assert any("CRC32" in e for e in inc["integrity"]["errors"])


def test_alternating_sessions_clean_and_abnormal(c_fixtures: Dict[str, Path]) -> None:
    clean_rep = dec.analyze_path(c_fixtures["SESS_CLEAN"] / "FWEXT")
    sess_c = clean_rep["sessions"]
    assert len(sess_c["records"]) == 2
    assert Path(sess_c["active"]["path"]).name == "SESS_0.BIN"
    assert sess_c["active"]["boot_seq"] == 2
    assert sess_c["active"]["boot_kind"] == 2  # COLD_CLEAN
    assert sess_c["older"]["state_name"] == "CLEAN"

    abn_rep = dec.analyze_path(c_fixtures["SESS_ABNORMAL"] / "FWEXT" / "DIAG")
    sess_a = abn_rep["sessions"]
    assert Path(sess_a["active"]["path"]).name == "SESS_1.BIN"
    assert sess_a["active"]["boot_kind"] == 3  # COLD_ABNORMAL
    assert sess_a["abnormal_detected"] is True


def test_mixed_signals_contradicting_evidence(c_fixtures: Dict[str, Path]) -> None:
    report = dec.analyze_path(c_fixtures["MIXED_CONTRADICT"] / "FWEXT" / "DIAG")
    inc = report["incidents"][0]
    best = inc["classification"]["best_hypothesis"]
    assert best is not None and best["id"] == "H1"
    assert len(best["contradicting_evidence"]) >= 2
    joined_con = " ".join(best["contradicting_evidence"])
    assert "熔断/隔离" in joined_con and "Z8BN" in joined_con


def test_privacy_alert_forbidden_z8fg(c_fixtures: Dict[str, Path], tmp_path: Path) -> None:
    raw = bytearray((c_fixtures["H1"] / "FWEXT" / "DIAG" / "ERR_0.BIN").read_bytes())
    tlv_off = struct.unpack_from("<I", raw, 0x100)[0]
    raw[tlv_off + 16 : tlv_off + 20] = b"Z8FG"
    total_bytes = struct.unpack_from("<I", raw, 0x08)[0]
    struct.pack_into("<I", raw, 0x0C, zlib.crc32(raw[16:total_bytes]) & 0xFFFFFFFF)

    leaked = tmp_path / "ERR_0.BIN"
    leaked.write_bytes(bytes(raw))
    report = dec.analyze_path(leaked)
    inc = report["incidents"][0]
    assert inc["integrity"]["crc_ok"] is True
    assert inc["privacy"]["ok"] is False
    assert any("Z8FG" in a for a in inc["privacy"]["alerts"])


def test_cli_modes_and_leftover_tmp(c_fixtures: Dict[str, Path], tmp_path: Path) -> None:
    dst_fwext = tmp_path / "FWEXT"
    shutil.copytree(c_fixtures["H1"] / "FWEXT", dst_fwext)
    (dst_fwext / "DIAG" / "ERR_NEW.TMP").write_bytes(b"ZERR" + b"\x00" * 40)

    proc = subprocess.run(
        [sys.executable, str(TOOLS_DIR / "z8_diag_decode.py"), str(dst_fwext), "--json", "--incident", "latest"],
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 0, proc.stderr
    parsed = json.loads(proc.stdout)
    assert parsed["leftover_tmp"]["complete_valid"] is False
    assert parsed["incidents"][0]["classification"]["best_hypothesis"]["id"] == "H1"


def test_chronological_sort_across_rotated_err_slots(c_fixtures: Dict[str, Path], tmp_path: Path) -> None:
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    diag_dir.mkdir(parents=True)
    raw_old = bytearray((c_fixtures["H2"] / "FWEXT" / "DIAG" / "ERR_0.BIN").read_bytes())
    raw_new = bytearray((c_fixtures["H5"] / "FWEXT" / "DIAG" / "ERR_0.BIN").read_bytes())

    def restamp(buf: bytearray, slot_idx: int, boot_seq: int, req_seq: int) -> bytes:
        struct.pack_into("<I", buf, 0x28, slot_idx)
        struct.pack_into("<I", buf, 0x2C, req_seq)
        struct.pack_into("<I", buf, 0x30, boot_seq)
        total = struct.unpack_from("<I", buf, 0x08)[0]
        struct.pack_into("<I", buf, 0x0C, zlib.crc32(buf[16:total]) & 0xFFFFFFFF)
        return bytes(buf)

    (diag_dir / "ERR_7.BIN").write_bytes(restamp(raw_old, 7, 1, 1))
    (diag_dir / "ERR_0.BIN").write_bytes(restamp(raw_new, 0, 2, 5))

    report = dec.analyze_path(diag_dir)
    assert [Path(x["path"]).name for x in report["incidents"]] == ["ERR_7.BIN", "ERR_0.BIN"]
    assert report["incidents"][0]["classification"]["best_hypothesis"]["id"] == "H2"
    assert report["incidents"][1]["classification"]["best_hypothesis"]["id"] == "H5"


def test_pvtr_preview_tearing_and_jelly_diagnosis(c_fixtures: Dict[str, Path]) -> None:
    diag_dir = c_fixtures["PVTR_TEAR"] / "FWEXT" / "DIAG"
    report = dec.analyze_path(diag_dir)
    assert len(report["incidents"]) == 1
    inc = report["incidents"][0]
    assert inc["integrity"]["ok"] is True
    assert inc["privacy"]["ok"] is True
    assert inc["header"]["trigger_kind"] == dec.TRIG_WARN
    assert inc["header"]["fw_ver"] == "04.71.e0"

    pv = inc["tlvs"]["PVTR"]
    assert pv["valid"] is True
    assert pv["stock_scan_wrap_cnt"] == 3
    assert pv["disp_mid_vsync_flip_cnt"] == 1
    assert pv["isp_gap_40ms_cnt"] == 2
    assert pv["max_scan_ring_dist"] == 6
    assert pv["isp_max_dt_us"] == 58400
    st = pv["state"]
    assert st["route_name"] == "LCD"
    assert st["isp_120hz"] is True
    assert st["layer0_active"] is False
    assert st["lut_active"] is False
    assert st["livephoto_active"] is False
    assert st["hdf_level"] == 0 and st["grain_level"] == 0
    assert st["c2_active_model_name"] == "M1U480"
    assert st["c2_ho_busy"] is True
    assert st["c2_ho_defers_nonzero"] is True
    assert st["fp_mode"] == 1

    pv_eva = [e for e in inc["eva"] if e["id"] == dec.EV_PV_SCAN_OVERLAP]
    assert len(pv_eva) == 1
    assert "C2=M1U480" in pv_eva[0]["summary"]

    pv_diag = inc["classification"]["preview_tearing_diagnosis"]
    assert pv_diag is not None
    assert pv_diag["detected"] is True
    assert pv_diag["severity"] == "VISIBLE_TEAR_OR_JELLY"
    assert set(pv_diag["causes"]) >= {"STOCK_SCAN_WRAP", "MID_VSYNC_FLIP", "ISP_GAP_40MS"}

    txt = dec.format_text_report(report)
    assert "[预览撕裂与果冻诊断 (PVTR)]" in txt
    assert "STOCK_SCAN_WRAP" in txt
    assert "- PVTR:" in txt


def test_afdm_afst_dual_model_and_strategy_diagnosis(c_fixtures: Dict[str, Path]) -> None:
    diag_dir = c_fixtures["AF_DUAL_STRATEGY"] / "FWEXT" / "DIAG"
    report = dec.analyze_path(diag_dir)
    assert len(report["incidents"]) == 1
    inc = report["incidents"][0]
    assert inc["integrity"]["ok"] is True
    assert inc["privacy"]["ok"] is True
    assert inc["header"]["trigger_kind"] == dec.TRIG_WARN
    assert len(inc["tlv_order"]) == 23
    assert "CARD" not in inc["tlvs"]
    assert "AFDM" in inc["tlvs"] and "AFST" in inc["tlvs"]

    # Enriched C2L3 coordinator fields
    c2l3 = inc["tlvs"]["C2L3"]
    assert c2l3["handoff_state"] == 0x12
    assert c2l3["tear_skips"] == 4
    assert c2l3["active_ticks_ok"] == 720
    assert c2l3["stock_coalesced"] == 360
    assert c2l3["handoff_defers"] == 2

    # Full AFDM structured decoding
    afdm = inc["tlvs"]["AFDM"]
    assert set(afdm["present"]) == {"ASY1", "M1B1", "AHD1", "FC2Z", "AC2Z", "ZRB1"}
    c2c = afdm["core2_coord"]
    assert c2c["active_model"] == 2 and c2c["active_model_name"] == "BIRD_C2"
    assert c2c["handoff_owner"] == 2 and c2c["stock_waiting"] is True
    assert c2c["active_30hz_ticks_ok"] == 720
    assert c2c["stock_coalesced_pings"] == 360
    assert c2c["handoff_defers"] == 2
    assert c2c["m1_load_err"] == 2
    assert c2c["m1_active"] is True and c2c["m1_qdata_clobbered"] is True
    assert c2c["route_b"]["veh_state"] == 1 and c2c["route_b"]["ani_state"] == 2
    assert c2c["route_b"]["last_err"] == 8

    ahd = afdm["auto_hd"]
    assert ahd["frames_ok"] == 110 and ahd["frames_err"] == 1
    assert ahd["crop_us"] == 3200 and ahd["infer_us"] == 11800 and ahd["dec_us"] == 1600
    assert ahd["e2e_us"] == 16600
    assert ahd["stale_drops"] == 3 and ahd["tear_skips"] == 4
    assert ahd["ani_std"] == 2 and ahd["veh_std"] == 3
    assert ahd["spikes_gt20ms"] == 2 and ahd["l0_fallback_cnt"] == 1

    bd = afdm["birds_dual"]
    assert bd["real_nn_frames"] == 420 and bd["pred_hold_frames"] == 18
    assert bd["stale_drops"] == 6 and bd["eye_fallbacks"] == 3
    assert bd["strict_eye_vetoes"] == 9 and bd["subj_confirm_vetoes"] == 5
    assert bd["b1_real_nn_applied"] == 260 and bd["load_shed_skips"] == 4
    assert bd["c2_err_count"] == 2 and bd["ewma_total_us"] == 17400
    assert bd["b1_last_confs"] == {"max_hb_conf": 820, "c2_top_score": 915}

    pd = afdm["people_dual"]
    assert pd["b1_hook_calls"] == 900 and pd["fc2z_b1_entries"] == 320
    assert pd["fc2z_b1_mbox_valid"] == 300 and pd["fc2z_b1_subj_matched"] == 280
    assert pd["fc2z_b1_rescues"] == 7 and pd["fc2z_b1_eye_refines"] == 31 and pd["fc2z_b1_geom_rejects"] == 4
    assert pd["drops"] == {"native_eye": 10, "non_human": 12, "age_drop": 8, "no_match": 15}
    assert pd["over_33ms_frames"] == 5 and pd["ewma_tick_us"] == 23800
    assert pd["c2_err_count"] == 1 and pd["bundle_mismatch_flags"] == 3
    assert pd["fc2z_live"]["active"] is True and pd["fc2z_live"]["zoom_x"] == 2.0 and pd["fc2z_live"]["face_count"] == 2

    ad = afdm["animal_dual"]
    assert ad["enabled"] is True and ad["active"] is True and ad["bundle_ready"] is True
    assert ad["trigger"] == 2 and ad["trigger_name"] == "NO_EYE_ZOOM"
    assert ad["animal_count"] == 2 and ad["sw1_active"] is True and ad["miss_streak"] == 2 and ad["last_err"] == 3
    assert ad["s36_runs"] == 88 and ad["zoom_runs"] == 60 and ad["patrol_1x_runs"] == 28
    assert ad["slot31_publishes"] == 75 and ad["b1_eye_refines"] == 34 and ad["b1_rescues"] == 9 and ad["b1_geom_rejects"] == 4
    assert ad["crop_us"] == 2700 and ad["s36_us"] == 10900
    assert ad["zoom_q8"] == 640 and ad["zoom_x"] == 2.5
    assert ad["eye_score"] == 790 and ad["head_score"] == 840 and ad["body_score"] == 910

    # Full AFST structured decoding
    afst = inc["tlvs"]["AFST"]
    assert set(afst["present"]) == {"ZSP1", "CVT1", "B1L4", "OSB1", "PLN1"}
    zsp = afst["subject_policy"]
    assert zsp["enabled"] is True and zsp["profile_name"] == "BIRD_ANIMAL"
    assert zsp["active_gid"] == 17 and zsp["last_orig_gid"] == -1
    assert zsp["part_active_cat"] == 6 and zsp["active_depth_bin"] == 9 and zsp["active_vz_q4"] == -12
    assert zsp["coast_active"] is True and zsp["anat_pose_lock"] == 2 and zsp["vip_kin_armed"] is True
    assert zsp["hook_calls"] == 500 and zsp["sticky_holds"] == 95 and zsp["decoy_blocks"] == 14
    assert zsp["depth_decoy_blocks"] == 11 and zsp["coast_holds"] == 22 and zsp["coast_reacqs"] == 18
    assert zsp["cross_gid_reacqs"] == 4 and zsp["anat_lock_holds"] == 16 and zsp["af_area_acqs"] == 7
    assert zsp["p4_fast_releases"] == 5 and zsp["p4_blink_holds"] == 12

    cvt = afst["cv_thresh"]
    assert cvt["enabled"] is True and cvt["last_subj_mode_name"] == "BIRDS"
    assert cvt["last_birds_afon"] is False and cvt["state_176ad"] is True
    assert cvt["active_rules_cnt"] == 3 and cvt["named_active_cnt"] == 5
    assert cvt["s1"]["calls"] == 240 and cvt["s1"]["admits"] == 60 and cvt["s1"]["rejects"] == 180
    assert cvt["s1"]["last_stock_th"] == 800 and cvt["s1"]["last_eff_th"] == 720 and cvt["s1"]["last_score"] == 745
    assert cvt["s1"]["last_is_track"] is True
    assert cvt["s2"]["calls"] == 75 and cvt["s2"]["admits"] == 55 and cvt["s2"]["rejects"] == 20
    assert cvt["birds_afon_frames"] == 0

    b1l4 = afst["b1_l4_sync"]
    assert b1l4["l4_hook_calls"] == 410 and b1l4["l4_sync_hits"] == 395 and b1l4["l4_eye_floor_hits"] == 84
    assert b1l4["last_sensor_w"] == 302 and b1l4["last_sensor_h"] == 302
    assert b1l4["last_valid"] is True and b1l4["last_mutated"] is True and b1l4["last_final_slot"] == 2

    osb = afst["osd_bias"]
    assert osb["total_calls"] == 350 and osb["trk_corrections"] == 290
    assert osb["bias_x_q8"] == -384 and osb["bias_y_q8"] == 256
    assert osb["bias_x_px"] == -1.5 and osb["bias_y_px"] == 1.0

    pln = afst["airplane_stab"]
    assert pln["cockpit_refines"] == 33 and pln["cockpit_holds"] == 9 and pln["whole_steers"] == 15
    assert pln["ref_kind_name"] == "NOSE" and pln["hold_ttl"] == 4
    assert pln["coh_dir"] == -1 and pln["coh_streak"] == 6

    # EV_AF_DUAL_ERR emitted in EVA
    af_eva = [e for e in inc["eva"] if e["id"] == dec.EV_AF_DUAL_ERR]
    assert len(af_eva) == 1
    assert "active_c2_model=2(BIRD_C2)" in af_eva[0]["summary"]

    # Actionable AF & Dual-Model Strategy Diagnosis
    af_diag = inc["classification"]["af_strategy_diagnosis"]
    assert af_diag is not None and af_diag["detected"] is True
    assert af_diag["active_pipeline"] == "BIRD_C2"
    joined_findings = "\n".join(af_diag["findings"])
    assert "M1 ABSENT" in joined_findings
    assert "AC2Z" in joined_findings
    assert "People Bundle Mismatch" in joined_findings
    assert "ZRB1" in joined_findings
    assert "30Hz" in joined_findings
    assert "树枝反误检" in joined_findings
    assert "ZSP1" in joined_findings
    assert "飞鸟双门槛提醒" in joined_findings
    assert "PLN1" in joined_findings
    assert len(af_diag["tuning_recommendations"]) >= 4

    txt = dec.format_text_report(report)
    assert "[双模型协同与对焦策略诊断 (AFDM / AFST)]" in txt
    assert "- AFDM:" in txt
    assert "- AFST:" in txt
