/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 Native Pure-EL1 Extensions Menu (Page 0x5D5)
 * & Dual-Slot CRC32 Config / C64 Store Persistence Engine.
 *
 * Linked into freed RX bank 0x401B0000..0x401E2000 (200 KiB).
 * STRICT INVARIANTS:
 *   - Zero writable .data/.bss globals in ROM (all state on kernel heap + DRAM 0xA1171B090).
 *   - Strict scalar (-mgeneral-regs-only, 0 FP/NEON, 0 Q-spills).
 *   - 0 Split LL/SC.
 *   - Pure-EL1 native runtime; zero external .wlm plugins or prio-28 threads.
 */
#ifndef Z8_EXT_MENU_H
#define Z8_EXT_MENU_H

#include <stddef.h>
#include <stdint.h>

#include "z8_nf_shared.h"
#include "z8_ai_ui_abi.h"
#include "z8_filmsim_abi.h"
#include "v71r7_lut_abi.h"
#include "live_ipc.h"
#include "slotcard.h"
#include "slotcard_cfg.h"
#include "sq_engine.h"
#include "fp_f2_ui.h"

/* ============================================================================
 * 1. Native Menu Constants (Setup Menu 0x297 Row 0 -> Child Page 0x5D5)
 * ============================================================================ */
#define EXT_PARENT_PAGE        0x0297u
#define EXT_PARENT_ROW_COUNT   45u     /* Row 0 = Z8 Extensions (0x2DE8), Rows 1..44 = stock 44 */
#define EXT_PARENT_ITEM_ID     0x2DE8u
#define EXT_CHILD_PAGE         0x05D5u
#define EXT_CHILD_ROWS         14u     /* Enough for root (7) and largest sub-view (FilmSim 11) */
#define EXT_ROW_BASE_ITEM      0x4820u /* 0x4820..0x482D (in-bounds <=0x4B98, disjoint from LUT 0x4800..0x4816) */

#define EXT_FIRST_TEXT_ID      0x1F50u
#define EXT_TITLE_TEXT_ID      0x1F50u
#define EXT_HELP_TEXT_ID       0x1F51u
#define EXT_EMPTY_TEXT_ID      0x1F52u
#define EXT_ROW_HELP_ID        0x1F53u
#define EXT_LAST_TEXT_ID       0x1F5Fu

#define EXT_LANG_JA            0u
#define EXT_LANG_EN            1u
#define EXT_LANG_ZH_CN         8u
#define EXT_LANG_ZH_TW         9u

/* 64-byte backward-compatible FLP1 Live Photo config (live-z8.0 / live-z8.1) */
#define EXT_LP_CFG_MAGIC       UINT32_C(0x31504C46) /* 'FLP1' */
#define EXT_LP_CFG_VERSION     1u
#define EXT_LP_CFG_MODEL       UINT32_C(0x00080311)
#define EXT_LP_CFG_BYTES       64u

/* 32-byte backward-compatible ZLT1 LUT config (FXLUT0.CFG / FXLUT1.CFG) */
#define EXT_LUT_CFG_MAGIC      UINT32_C(0x31544C5A) /* 'ZLT1' */
#define EXT_LUT_CFG_VERSION    1u
#define EXT_LUT_CFG_BYTES      32u

/* 32-byte Portrait Video persisted config (PORT0.CFG / PORT1.CFG; legacy PORTRAIT0/1.CFG read fallback) */
#define EXT_PT_CFG_MAGIC       UINT32_C(0x3154505A) /* 'ZPT1' */
#define EXT_PT_CFG_VERSION     1u
#define EXT_PT_CFG_BYTES       32u

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t bytes;
    uint32_t seq;
    uint32_t crc32;
    uint8_t  master_on;
    uint8_t  preview_on;
    uint8_t  still_on;
    uint8_t  live_on;
    uint8_t  reserved[12];
} ExtLutCfg;
_Static_assert(sizeof(ExtLutCfg) == EXT_LUT_CFG_BYTES, "ExtLutCfg must be 32 B");

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t bytes;
    uint32_t seq;
    uint32_t crc32;
    uint8_t  portrait_on;
    uint8_t  reserved[15];
} ExtPortraitCfg;
_Static_assert(sizeof(ExtPortraitCfg) == EXT_PT_CFG_BYTES, "ExtPortraitCfg must be 32 B");

/* ============================================================================
 * 2. Native Menu RO Descriptor Types (matching stock Nikon Z8 C3.11 ABI)
 * ============================================================================ */
typedef int (*ExtMenuCallback)(void *);

typedef struct {
    uint32_t words[11];
} ExtMenuRow;
_Static_assert(sizeof(ExtMenuRow) == 44u, "ExtMenuRow must be 44 bytes");

typedef struct {
    uint64_t        event;
    ExtMenuCallback callback;
    uint64_t        guard;
    uint64_t        target;
} ExtMenuEventEntry;
_Static_assert(sizeof(ExtMenuEventEntry) == 32u, "ExtMenuEventEntry must be 32 bytes");

typedef struct {
    uint32_t    flags;
    uint32_t    pad0;
    const void *layout;
    const void *rows;
    const void *events;
    uint16_t    count;
    int16_t     viewport[4];
    uint8_t     tail[38];
} ExtMenuDescriptor;
_Static_assert(sizeof(ExtMenuDescriptor) == 80u, "ExtMenuDescriptor must be 80 bytes");

/* Generated pure-const RO tables in ext_menu_ro_tables.c */
extern const ExtMenuDescriptor v71nf_setup_parent_desc;
extern const ExtMenuRow        v71nf_setup_parent_rows[EXT_PARENT_ROW_COUNT];
extern const void *const       v71nf_setup_parent_events[EXT_PARENT_ROW_COUNT];
extern const ExtMenuEventEntry v71nf_setup_parent_ext_event_prog[59];

extern const ExtMenuDescriptor v71nf_ext_child_desc;
extern const ExtMenuCallback   v71nf_ext_child_vector[5];
extern const uint32_t          v71nf_ext_child_layout[7][17];
extern const ExtMenuRow        v71nf_ext_child_rows[EXT_CHILD_ROWS];
extern const void *const       v71nf_ext_child_events[EXT_CHILD_ROWS];
extern const ExtMenuEventEntry v71nf_ext_child_event_table[16];

/* Generated pure-const RO tables in sq_native_ro_tables.c (Video Menu + g2 + g1) */
extern const ExtMenuDescriptor v71nf_video_parent_desc;
extern const ExtMenuDescriptor v71nf_sq_video_child_desc;
extern const ExtMenuCallback   v71nf_sq_video_child_vector[5];
extern const ExtMenuCallback   v71nf_sq_g2_grid_vector[5];
extern const ExtMenuCallback   v71nf_sq_g2_pick_vector[5];
extern const ExtMenuDescriptor v71nf_sq_g2_pick_desc;
extern const ExtMenuCallback   v71nf_sq_g1_grid_vector[5];
extern const ExtMenuCallback   v71nf_sq_g1_pick_vector[5];
extern const ExtMenuDescriptor v71nf_sq_g1_pick_desc;

/* Generated pure-const RO tables in fp_f2_ro_tables.c (Photo f2 Page 0x1D1 + 0x221, Bank 29) */
extern const ExtMenuCallback   v71nf_fp_f2_grid_vector[5];
extern const ExtMenuCallback   v71nf_fp_f2_pick_vector[5];
extern const ExtMenuDescriptor v71nf_fp_f2_pick_desc;

/* Native S&Q UI Callbacks (sq_native_ui.c) */
int  sq_video_menu_entry(void *page);
int  sq_video_menu_exit(void *page);
int  sq_video_menu_refresh(void *page);
int  sq_video_menu_activate(void *action);
int  sq_video_menu_back_action(void *action);
void sq_video_menu_timer(void);

int  sq_g2_entry(void *page);
int  sq_g2_refresh(void *page);
int  sq_g2_pick_entry(void *page);
int  sq_g2_pick_select_sq(void *action);
int  sq_g2_pick_select_none(void *action);

int  sq_g1_grid_entry(void *page);
int  sq_g1_grid_refresh(void *page);
int  sq_g1_pick_entry(void *page);
int  sq_g1_pick_select_sq(void *action);
int  sq_g1_pick_select_disable(void *action);

int  sq_native_lookup_text(int32_t language, uint32_t text_id,
                           const uint16_t **text_out, uint32_t *bytes_out);

/* ============================================================================
 * 3. Native UI Callbacks & Text Lookup (ext_menu_ui.c)
 * ============================================================================ */
int ext_menu_entry(void *page);
int ext_menu_exit(void *page);
int ext_menu_refresh(void *page);
int ext_menu_activate(void *action);
int ext_menu_back_action(void *action);
int ext_menu_help_action(void *action);
void ext_menu_timer(void);

/* Shared native list end-of-list bounce bar (widget 0x4BA3) helpers (ext_menu_ui.c).
 * Every dynamic-row-count list controller must cancel any in-flight overscroll bounce
 * animation (0x403D8864) before mutating rows and run stock step 4 (0x403AED8C) after
 * ROM_SCROLLBAR so 0x4BA3 tracks the new bottom margin (or hides on short lists). */
void ext_menu_cancel_bounce(void *page);
void ext_menu_relayout_end_bar(void *page);
int  ext_menu_touch_busy(void);

int v71nf_ext_menu_lookup_text(int32_t language, uint32_t text_id,
                               const uint16_t **text_out, uint32_t *bytes_out);

/* ============================================================================
 * 4. Config Persistence, Safe Bypass & C64 Sync Engine (ext_cfg.c)
 * ============================================================================ */
void v71nf_ext_cfg_worker_step(void);
void v71nf_ext_cfg_on_card_change(void);
void v71nf_ext_cfg_c64_pre_shutdown_flush(void);

/* Snapshot & instant EL1 apply helpers called from ext_menu_ui.c (0 card I/O!) */
typedef struct {
    uint8_t  live_req;
    uint8_t  live_mute;
    uint8_t  live_pb_key;
    uint8_t  live_phase;
    uint8_t  live_storage;
    uint8_t  live_format; /* 0 = Apple Live Photo, 1 = Android Motion Photo, 2 = Dual */
    uint8_t  live_pad[2];
    uint32_t live_tx;
    uint32_t live_tx_err;
    uint32_t live_encoded;
    uint32_t live_pb_frames;

    Z8FilmSimConfig fs_cfg;
    Z8FilmSimStatus fs_status;

    V71r7LutIpcState lut_state;

    uint32_t portrait_on;
    uint32_t c64_limit;
    uint32_t c64_hide_c20;
    uint32_t c64_used_slots;
    uint32_t c64_head_gen;
    uint32_t c64_commits;
    uint32_t c64_status;
    uint32_t pref_drive;
    uint32_t active_drive;
    uint32_t safe_bypass;
    uint32_t bypass_reason;
    uint32_t xm6_diag_state;
    uint32_t xm6_diag_mask;
    uint32_t cfg_saves_ok;
    uint32_t cfg_saves_err;
    uint32_t init_dir_err;

    uint32_t sq_master_on;
    uint32_t sq_mode;
    uint32_t sq_mute_on;
    uint32_t sq_g1_slot_mask;
    uint32_t sq_g2_btn_mask[4];
    uint32_t sq_active_bank;
    uint32_t sq_f6_on;
    uint32_t sq_sessions;
    uint32_t sq_vui_patched;
    uint32_t sq_audio_muted;
    uint32_t sq_isp_seen;
    uint32_t sq_isp_kept;
    uint32_t sq_isp_dropped;
    uint32_t sq_w5_padded;
    uint32_t sq_hotkey_cycles;
    uint32_t sq_dial_steps;
    uint32_t sq_imenu_hits;
    uint32_t sq_last_cap_num;
    uint32_t sq_last_cap_den;
    uint32_t sq_last_out_num;
    uint32_t sq_last_out_den;

    /* Face Priority, Native Sky-Blue Focus Box & On-Camera Face Registration */
    uint32_t fp_mode;
    uint32_t fp_blue_box_on;
    uint32_t fp_sensitivity;
    uint32_t fp_multi_vip_policy;
    uint32_t fp_hotkey_btn;
    uint32_t fp_active_vip_blue;
    int32_t  fp_active_vip_person;
    uint32_t fp_promotions;
    uint32_t fp_blue_recolors;
    uint32_t fp_models_mask;
    uint32_t fp_person_count;
    uint32_t fp_enroll_state;
    uint32_t fp_enroll_err;
    uint32_t fp_gal_save_status;
    uint32_t fp_voice_mode;
    uint32_t fp_auto_learn_on;
    uint32_t fp_auto_learn_updates;
    uint32_t fp_enroll_trigger_mode;
    Z8AiPersonSummary fp_persons[Z8_ENROLL_MAX_UI_PERSONS];

    /* AI AF Optimization (SubjectPolicy v2 + Hook B1 + Wave 2) */
    uint32_t af_follow_subject;
    uint32_t af_master_on;
    uint32_t af_preset;
    uint32_t af_pol_feat_mask;
    uint32_t af_b1_feat_mask;
    uint32_t af_wave2_on;
    uint32_t af_b1_enabled;
    uint32_t af_cfg_override;
    uint32_t af_pol_hits;
    uint32_t af_b1_hits;
    uint32_t af_w2_hits;

    /* Core 2 HD Sub-NPU Menu State */
    uint32_t af_c2_hd_mode;
    uint32_t af_birds;            /* the subject is Birds: scene, style and stability do not apply */
    uint32_t af_bird_on;
    uint32_t af_c2_submits;
} ExtSnapshot;

#define EXT_LP_FMT_APPLE   0u
#define EXT_LP_FMT_ANDROID 1u
#define EXT_LP_FMT_DUAL    2u
#define EXT_LP_FMT_COUNT   3u

void ext_cfg_snapshot(ExtSnapshot *out);
void ext_cfg_apply_live(uint8_t req, uint8_t mute, uint8_t pb_key);
void ext_cfg_apply_live_storage(uint8_t storage_target);
void ext_cfg_apply_live_format(uint8_t format);
uint32_t ext_cfg_get_live_format(void);
void ext_cfg_apply_filmsim(const Z8FilmSimConfig *cfg);
void ext_cfg_apply_lut(uint8_t master_on, uint8_t preview_on, uint8_t still_on, uint8_t live_on);
void ext_cfg_clear_lut(void);
void ext_cfg_reset_lut_preview(void);
void ext_cfg_apply_portrait(uint32_t on);
void ext_cfg_apply_sq_master(uint32_t master_on);
void ext_cfg_apply_sq_mode_mute(uint32_t mode, uint32_t mute_on);
void ext_cfg_apply_sq_reset_mode(void);
void ext_cfg_apply_sq_reset_all(void);
void ext_cfg_apply_faceprio(uint32_t mode, uint32_t blue_box_on, uint32_t sensitivity,
                            uint32_t multi_vip_policy, uint32_t hotkey_btn);
void ext_cfg_apply_face_voice_mode(uint32_t voice_mode);
void ext_cfg_apply_face_auto_learn(uint32_t auto_learn_on);
void ext_cfg_apply_face_trigger_mode(uint32_t trigger_mode);
void ext_cfg_apply_face_gal_op(uint32_t op, uint32_t slot);
void ext_cfg_follow_subject(uint32_t on);
void ext_cfg_bird_af(uint32_t on);
void ext_cfg_apply_af_opt(uint32_t master_on, uint32_t preset, uint32_t pol_feat_mask,
                          uint32_t b1_feat_mask, uint32_t wave2_on);
void ext_cfg_apply_af_c2(uint32_t c2_hd_mode);
typedef struct {
    uint8_t  idx;       /* 0..127: 9..63 = Photo C-10..C-64, 73..127 = Video C-10..C-64 */
    uint8_t  bank;      /* 0 = Photo, 1 = Video */
    uint8_t  slot_num;  /* 10..64 */
    uint8_t  is_fc;     /* 1 = Flexible Color (type 0x20), 0 = standard custom */
    char     name[24];  /* NUL-terminated sanitized ASCII name from record[0x10..0x23] */
} ExtC64SlotSummary;

void ext_cfg_apply_c64_limit(uint32_t limit);
void ext_cfg_apply_c64_hide_c20(uint32_t on);
uint32_t ext_cfg_list_c64_slots(ExtC64SlotSummary *out, uint32_t cap);
int  ext_cfg_delete_c64_slot(uint32_t idx);
void ext_cfg_apply_pref_drive(uint32_t pref_drive);
void ext_cfg_request_action(uint32_t act_bit);

/* Pure codec helpers (also unit-tested directly on host under ASan+UBSan!) */
uint32_t ext_crc32_ieee(const uint8_t *p, uint32_t n);
void ext_lp_cfg_encode(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                       uint32_t req, uint32_t mute, uint32_t pb_key_cfg);
void ext_lp_cfg_encode_ex(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                          uint32_t req, uint32_t mute, uint32_t pb_key_cfg,
                          uint32_t storage_target);
void ext_lp_cfg_encode_v2(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                          uint32_t req, uint32_t mute, uint32_t pb_key_cfg,
                          uint32_t storage_target, uint32_t format);
int  ext_lp_cfg_decode(const uint8_t *p, uint32_t bytes, uint64_t *gen,
                       uint32_t *req, uint32_t *mute, uint32_t *pb_key_cfg);
int  ext_lp_cfg_decode_ex(const uint8_t *p, uint32_t bytes, uint64_t *gen,
                          uint32_t *req, uint32_t *mute, uint32_t *pb_key_cfg,
                          uint32_t *storage_target);
int  ext_lp_cfg_decode_v2(const uint8_t *p, uint32_t bytes, uint64_t *gen,
                          uint32_t *req, uint32_t *mute, uint32_t *pb_key_cfg,
                          uint32_t *storage_target, uint32_t *format);
void ext_lut_cfg_finalize(ExtLutCfg *c, uint32_t seq);
int  ext_lut_cfg_valid(const ExtLutCfg *c);
void ext_pt_cfg_finalize(ExtPortraitCfg *c, uint32_t seq);
int  ext_pt_cfg_valid(const ExtPortraitCfg *c);

#endif /* Z8_EXT_MENU_H */
