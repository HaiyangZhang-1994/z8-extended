/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.65 Concurrency Hardening) Real-Production Host Test Harness.
 *
 * Links ALL FIVE real modified production translation units simultaneously:
 *   1. work/allinone/z8_ai_async_loader.c
 *   2. work/faceprio/integration/z8_xm6_c2_probe.c
 *   3. work/pb-fix37/z8_m1_u384_arm64.c
 *   4. work/faceprio/integration/z8_faceprio_worker.c
 *   5. work/allinone/z8_hook_b1_af_roi.c
 *
 * Built and executed under BOTH ASan+UBSan and ThreadSanitizer (TSan).
 */
#ifndef CONC_PROD_HARNESS_H
#define CONC_PROD_HARNESS_H

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_nf_shared.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_ai_async_loader.h"
#include "z8_ai_ui_abi.h"
#include "z8_faceprio_abi.h"
#include "z8_faceprio_worker.h"
#include "z8_face_geom_v2.h"
#include "z8_facenp_runtime.h"
#include "z8_birdnp_runtime.h"
#include "z8_a1a_reid.h"
#include "z8_land5_int8.h"
#include "z8_af_b1_abi.h"
#include "z8_xm6_reid_abi.h"
#include "z8_xm6_c2_probe.h"
#include "z8_m1_u384_arm64.h"
#include "z8_enroll_hud_card.h"
#include "z8_face_vault.h"
#include "z8_pbface.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exact layout matching work/faceprio/integration/z8_faceprio_worker.c:496-525 */
typedef struct z8_fp_worker_host_env {
    z8_nf_ctrl_view_t   *nf_ctrl;
    uint32_t            *standby_quiesce;
    z8_faceprio_state_t *fp_state;
    z8_face_gallery_t   *fp_gallery;
    int8_t              *fp_scratch_32k;
    z8_subject_db_t    **subject_db_ptr;
    int16_t              cv_frame_w;
    int16_t              cv_frame_h;
    void               *(*heap_alloc)(uint32_t bytes, uint32_t flags);
    int                 (*pool_lock_timed)(uint32_t tmout_ms);
    void                (*pool_unlock)(void);
    int                 (*pool_owns_source)(uintptr_t y_raw);
    uint64_t            (*now_us)(void);
    int                 (*spawn_task)(void *ctx, void (*entry)(void *));
    Z8AiHubState              *hub;
    Z8AfB1State               *afb1;
    void                      *slot3_arena_va;
    uint32_t                   slot3_arena_dsp_va;
    const z8_facenp_dsp_ops_t *dsp_ops;
    int32_t                   *ss_selected_gid;
    Z8AiUiState               *ai_ui;
    uintptr_t                (*raw_to_cached)(uintptr_t raw, size_t bytes);
    void                     (*dcache_ivac_range)(uintptr_t cached_addr, size_t bytes);
    uint32_t                 (*read_photo_video_mode)(void);
    uint32_t                 (*read_subj_detect_mode)(uint32_t is_video);
    int                      (*read_c0_submit)(uint64_t *out_seq, uint64_t *out_us);
} z8_fp_worker_host_env_t;

/* Worker host test bindings exported by real z8_faceprio_worker.c */
extern void     z8_faceprio_worker_set_host_env(const z8_fp_worker_host_env_t *env);
extern void     z8_faceprio_worker_set_host_dv_mbox(z8_fp_dv_mbox_t *dv);
extern void     z8_faceprio_worker_set_host_face_telem(z8_fp_face_telem_t *ft);
extern void    *z8_conc_host_fp_worker_ctx_get(int create, uint32_t part);
extern int      z8_conc_host_pbf_infer(void *pbf_ptr);
extern int      z8_conc_host_pbf_worker_step(void);
extern void     z8_conc_host_setup_gal_v2(const Z8FaceGalleryV2 *gal_v2);
extern void     z8_conc_host_seed_enroll_roi(const uint8_t *y96, const uint8_t *uv96);
extern uint32_t z8_conc_host_get_enroll_pend_mask(void);
extern uint32_t z8_conc_host_get_gal_v2_count(void);
extern void     z8_conc_host_reset_ctx_state(void);

extern int z8_faceprio_cpu1_worker_run_owned_frame(
    const z8_subject_db_t *db,
    const z8_nv12_frame_t *owned_frame,
    int32_t                cv_frame_w,
    int32_t                cv_frame_h
);

typedef enum conc_c2_mock_mode {
    CONC_C2_NORMAL                 = 0,
    CONC_C2_TIMEOUT_CONFIRM_CANCEL = 1,
    CONC_C2_TIMEOUT_UNCONFIRMED    = 2,
    CONC_C2_STALE_RESP_SEQ         = 3,
    CONC_C2_DSP_ERROR              = 4
} conc_c2_mock_mode_t;

#define CONC_VFS_MAX_FILES    16u
#define CONC_VFS_MAX_FDS      32u
#define CONC_SLOT3_ARENA_SZ   0x00180000u /* 1.5 MiB exact QData Slot 3 size */
#define CONC_SLOT3_DSP_BASE   0x42000000u
#define CONC_L744_TARGET_SZ   0x00200000u /* 2.0 MiB for Large-744 (> 0x180000) */
#define CONC_M1_POOL_SZ       0x01100000u /* >= 0xC70000 + 3.7 MiB */
#define CONC_M1_DSP_BASE      0x44000000u

typedef struct conc_vfs_file {
    char     path[96];
    uint8_t *data;
    uint32_t size;
    uint32_t fail_after_bytes; /* 0 = no fail; >0 = return I/O error once offset >= fail_after_bytes */
} conc_vfs_file_t;

typedef struct conc_vfs_fd {
    int      in_use;
    int      file_idx;
    uint32_t pos;
    uint32_t read_calls;
} conc_vfs_fd_t;

typedef struct conc_prod_env {
    /* Shared zero-LL/SC resource guard & AI Hub */
    Z8AiResGuardState      rg;
    Z8AiHubState           hub;
    Z8AiExtSlotsState      ext_slots;
    z8_ai_loader_ops_t     ldr_ops;
    Z8Xm6C2HostOps         c2_ops;
    Z8M1U384ArmState       m1_st;
    Z8M1Arm64HostOps       m1_ops;
    Z8AfB1State            afb1;
    z8_af_b1_host_env_t    b1_env;
    z8_nf_ctrl_view_t      nf_ctrl;
    uint32_t               standby_quiesce;
    z8_faceprio_state_t    fp_state;
    z8_face_gallery_t      fp_gallery;
    int8_t                 fp_scratch_32k[32768];
    z8_subject_db_t        subject_db;
    z8_subject_db_t       *subject_db_ptr;
    Z8AiUiState            ai_ui;
    z8_fp_dv_mbox_t        dv_mbox;
    z8_fp_face_telem_t     face_telem;
    int32_t                ss_selected_gid;
    int16_t                b1_frame_rect[4];
    int16_t                b1_af_rect[4];
    uint32_t               b1_gyro_state;
    uint8_t                b1_af_in_focus;
    uint8_t                b1_manual_active;
    uint32_t               b1_manual_override;
    uint32_t               b1_switch_cmd;
    uint32_t               b1_photo_af_mode;

    /* Real backing buffers (dynamically allocated once per reset) */
    uint8_t               *bounce_64k;
    uint8_t               *slot3_arena;     /* 1.5 MiB QData Slot 3 (telem/req/resp + +0x50000 model) */
    uint8_t               *slot3_staging;   /* 1.5 MiB staging */
    uint8_t               *a1a_target;      /* 256 KiB */
    uint8_t               *a1a_staging;     /* 256 KiB */
    uint8_t               *land5_target;    /* 128 KiB */
    uint8_t               *land5_staging;   /* 128 KiB */
    uint8_t               *ipu_target;      /* 2.0 MiB (normal + Large-744) */
    uint8_t               *ipu_staging;     /* 2.0 MiB */
    uint8_t               *ipu_rom_bak;     /* 256 KiB */
    uint8_t               *m1_dsp_pool;     /* M1 QDATA pool */
    uint8_t                m1_mgr_buf[2048];
    uint8_t               *lv_y;            /* 384x256 Y */
    uint8_t               *lv_uv;           /* 384x128 UV */

    /* Hardware register mocks (all accessed atomically for TSan cleanliness) */
    uint8_t                c2_fw_loaded2;
    uint8_t                c2_loader_fault;
    uint32_t               c2_state;
    uint32_t               c2_mailbox[4];
    uint32_t               ipu_busy_mask;   /* 0 = idle */
    uint8_t                ipu_ready_flag;
    uint64_t               ipu_dir6_entry;
    uint32_t               safe_bypass_flag;
    uint32_t               photo_video_sw;
    uint32_t               photo_subj_detect;
    uint32_t               c0_seq_counter;
    uint64_t               clock_us;

    /* Programmable Core 2 & Loader fault injection controls */
    uint32_t               c2_mock_mode;
    uint32_t               c2_submit_calls;
    uint32_t               c2_cancel_calls;
    void                  *c2_last_req_ptr;
    uint32_t               c2_last_req_seq;
    uint32_t               c2_route_worker_to_real_dispatch;
    uint32_t               ldr_ipu_probe_count;
    uint32_t               ldr_c2_probe_count;
    uint32_t               ldr_flip_ipu_busy_on_probe;  /* >0: flip busy AFTER returning idle on Nth probe */
    uint32_t               ldr_flip_c2_busy_on_probe;   /* >0: flip mailbox busy AFTER returning idle on Nth probe */
    uint32_t               ldr_flip_ipu_busy_on_read;   /* >0: flip IPU busy on Nth card_read during L744 */
    uint32_t               ldr_card_reads_total;
    uint32_t               ldr_live_civac_hits;
    uint32_t               ldr_ipu_reboot_calls;
    uint32_t               ldr_fail_ipu_reboot;
    uint32_t               ldr_flip_busy_on_reboot_fail;

    /* Concurrency & mutual exclusion invariants (atomic!) */
    uint32_t               ws_active_now;
    uint32_t               ws_max_overlap;
    uint32_t               ws_overlap_violations;
    uint32_t               ws_entries_total;
    uint32_t               reader_in_infer_now;
    uint32_t               slot3_reader_now;
    uint32_t               cpu_mdl_reader_now;
    uint32_t               loader_live_write_now;
    uint32_t               loader_vs_reader_violations;
    uint32_t               c2_inflight_overlap_violations;
    uint32_t               heap_alloc_calls;
    uint32_t               bird_infer_calls;
    uint32_t               facenp_infer_calls;
    uint32_t               a1a_infer_calls;
    uint32_t               land5_infer_calls;
    uint32_t               reid_step_calls;
    uint32_t               infer_delay_iters;

    /* Optional callback on every card_read for custom test hooks */
    void                 (*on_card_read)(uint32_t read_num, const char *path);

    /* Virtual filesystem & tracked allocations */
    pthread_mutex_t        vfs_mu;
    conc_vfs_file_t        vfs_files[CONC_VFS_MAX_FILES];
    uint32_t               vfs_file_count;
    conc_vfs_fd_t          vfs_fds[CONC_VFS_MAX_FDS];
    pthread_mutex_t        alloc_mu;
    void                  *tracked_allocs[128];
    uint32_t               tracked_alloc_cnt;
    pthread_mutex_t        pool_mu;
} conc_prod_env_t;

extern conc_prod_env_t g_conc;

void conc_env_init(void);
void conc_env_destroy(void);
void conc_env_reset(void);

/* Virtual filesystem helpers */
void conc_vfs_put(const char *path, const void *data, uint32_t size, uint32_t fail_after_bytes);
void conc_vfs_clear(void);

/* Synthetic valid model payload builders (caller frees returned buffer) */
uint8_t *conc_make_z8m1_facenp(uint32_t *out_sz, uint32_t tag_byte);
uint8_t *conc_make_z8m1_birdnp(uint32_t *out_sz, uint32_t tag_byte);
uint8_t *conc_make_z8m1_a1a(uint32_t *out_sz, uint32_t tag_byte);
uint8_t *conc_make_z8m1_land5(uint32_t *out_sz, uint32_t tag_byte);
uint8_t *conc_make_z8m1_l744(uint32_t *out_sz, uint32_t payload_sz, uint32_t tag_byte);
uint8_t *conc_make_m1u384_bundle(uint32_t *out_sz);

/* Scene / subject / gallery helpers */
void conc_setup_live_face_scene(int with_vip_gal);
void conc_setup_live_bird_scene(void);
void conc_commit_slot_sync(z8_ai_slot_id_t slot_id, uint32_t flags);
void conc_set_c2_mailbox_idle(int idle);

/* Deterministic injection hook installer */
void conc_set_inject_hook(void (*fn)(uint32_t pt, uint32_t a0, uint32_t a1));

#ifdef __cplusplus
}
#endif

#endif /* CONC_PROD_HARNESS_H */
