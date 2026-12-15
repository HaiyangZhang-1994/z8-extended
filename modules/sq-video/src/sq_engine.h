/* SPDX-License-Identifier: MIT
 * Nikon Z8 C 4.16 Zero-Fenestra Pure-EL1 Slow & Quick Motion (S&Q) Engine.
 *
 * Unified Native-UX Overcrank (Slow Motion) + Undercrank (Fast Motion) architecture:
 *   - Overcrank (Modes 1..5): overrides Pipeline A (H.264/H.265) + Pipeline B
 *     (ProRes 422 HQ / ProRes RAW / N-RAW) muxer fps_den/fps_num, Wave5 dual
 *     VPS + SPS VUI timing, and Nikon NCTG Tag 0x0016 playback FPS, with
 *     optional auto-mute.
 *   - Undercrank (Modes 6..11): decimates ISP frames at 1/N (2x..30x) on both
 *     Pipeline A and Pipeline B (independent isp_seen / isp_seen_b lockstep
 *     for dual-stream Mode 3), paired with Wave5 4-frame clean tail-padding.
 *   - Native Video Shooting Menu (Page 0x0FE Row 45 -> Child Page 0x551):
 *       * Embedded natively alongside stock video settings for S&Q mode + Auto-Mute.
 *   - Native g2 Custom Controls (Page 0x1F6 + Page 0x235 Row 94):
 *       * Bind ANY of the 16 dial-capable body buttons per Custom Bank A/B/C/D.
 *       * Native [Btn+Dial] + S&Q (72x36 0x810C) icons & localized focus label.
 *       * Hold bound button + Main/Sub Command Dial switches S&Q rates live with
 *         immediate Nikon-yellow LiveView OSD feedback (including [S&Q] <DIAL> OFF).
 *       * Supports native f6 (Release button to use dial, setting 0x02001775) latch
 *         with 5s auto-timeout and instant cancel on re-press / shutter / menu / OK.
 *       * Clean NVRAM (0 = None) + automatic self-healing if user reassigns button.
 *   - Native g1 Custom i-Menu (Page 0x1F4 + Page 0x1F5 Row 39) + Video i-Menu (Page 0x5D8):
 *       * Assign S&Q to ANY of the 12 Video i-Menu tiles (zero hardcoded hijacking).
 *       * Clean NVRAM (38 = Disable) + automatic self-healing + live OK/Dial switching.
 *   - Extension Menu (Page 0x5D5 -> S&Q): mirrors 3D LUT — master switch, reset mode,
 *     bound g2/g1 summary, and runtime telemetry diagnostics.
 *
 * STRICT INVARIANTS:
 *   - Linked in .ext_menu (0x401B0000..0x401E2000).
 *   - ZERO writable .data/.bss globals (state at boot-cleared 0xA1171B800).
 *   - Strict scalar (-mgeneral-regs-only, 0 FP/NEON, 0 Q-spills, 0 Split LL/SC).
 */
#ifndef Z8_SQ_ENGINE_H
#define Z8_SQ_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#include "z8_nf_shared.h"

#define EXT_SQ_CFG_MAGIC        UINT32_C(0x3151535A) /* 'ZSQ1' */
#define EXT_SQ_CFG_VERSION_V1   1u
#define EXT_SQ_CFG_VERSION      2u
#define EXT_SQ_CFG_BYTES        32u

#define Z8_SQ_OSD_FLAG          UINT32_C(0x80000000)
#define Z8_SQ_OSD_HOLD_BIT      UINT32_C(0x40000000) /* Active Press+Dial / f6 latch highlight */

/* OSD orientation modes returned by z8_sq_osd_pose_rot() */
#define Z8_SQ_OSD_ROT_LAND      0u /* 110x44 horizontal on landscape canvas */
#define Z8_SQ_OSD_ROT_CW90      1u /* 44x110 rotated 90 deg CW (pose=1 left grip-up) */
#define Z8_SQ_OSD_ROT_CCW270    2u /* 44x110 rotated 270 deg CW / 90 deg CCW (pose=2 right) */
#define Z8_SQ_OSD_ROT_PORT_UP   3u /* 110x44 upright on transposed 480x720 / 960x1280 canvas */

/* Native Video Shooting Menu, g2 Custom Controls, g1 Custom i-Menu, & Video i-Menu IDs */
#define Z8_SQ_IMENU_MODE_VIDEO     165u    /* 0xA5: Video i-menu mode_id at 0xA032F82A4 */
#define Z8_SQ_IMENU_PAGE_LAND      0x05D8u /* Landscape Video/Photo i-menu top page */
#define Z8_SQ_IMENU_PAGE_PORT      0x061Fu /* Portrait Video/Photo i-menu top page */
#define Z8_SQ_IMENU_TEXT_BASE      0x1F60u /* 0x1F60..0x1F6B (12 multilingual i-menu banners) */
#define Z8_SQ_IMENU_TEXT_LAST      0x1F6Bu
#define Z8_SQ_TITLE_TEXT_ID        0x1F6Cu /* "Slow & Quick (S&Q)" / "慢与快动作 (S&Q)" */
#define Z8_SQ_HELP_TEXT_ID         0x1F6Du /* Native menu / g2 help string */

/* Native Photo f2 Custom Controls (Page 0x1D1 + Page 0x221 Row 119 Face Priority) */
#ifndef Z8_FP_F2_TITLE_TEXT_ID
#define Z8_FP_F2_TITLE_TEXT_ID     0x1F6Eu /* "Registered face priority" / localized */
#endif
#ifndef Z8_FP_F2_HELP_TEXT_ID
#define Z8_FP_F2_HELP_TEXT_ID      0x1F6Fu /* Native f2 "?" help text */
#endif
#ifndef Z8_FP_F2_MENU_ICON_BMP
#define Z8_FP_F2_MENU_ICON_BMP     UINT32_C(0x810D) /* 72x36 8-bit grayscale PNG */
#endif
#ifndef Z8_FP_F2_PICK_ITEM
#define Z8_FP_F2_PICK_ITEM         0x3012u
#endif
#ifndef Z8_FP_F2_NONE_ITEM
#define Z8_FP_F2_NONE_ITEM         0x32A6u
#endif

#define Z8_SQ_VIDEO_PARENT_PAGE    0x00FEu
#define Z8_SQ_VIDEO_PARENT_ROWS    46u     /* 45 stock + Row 45 S&Q (0x2DE9) */
#define Z8_SQ_VIDEO_PARENT_ITEM    0x2DE9u
#define Z8_SQ_VIDEO_CHILD_PAGE     0x0551u
#define Z8_SQ_VIDEO_CHILD_ROWS     13u     /* Off + 5 Slow + 6 Fast + Back */
#define Z8_SQ_VIDEO_ROW_BASE_ITEM  0x3000u /* 0x3000..0x300C (globally unused <=0x4B98) */

#define Z8_SQ_G2_GRID_PAGE         0x01F6u
#define Z8_SQ_G2_PICK_PAGE         0x0235u
#define Z8_SQ_G2_PICK_ROWS         95u     /* 94 stock (0..93) + Row 94 S&Q (0x3010) */
#define Z8_SQ_G2_PICK_ITEM         0x3010u
#define Z8_SQ_G2_NONE_ITEM         0x32D0u
#define Z8_SQ_G2_BTN_COUNT         16u     /* 16 dial-capable body buttons on Page 0x1F6 */

#define Z8_SQ_G1_GRID_PAGE         0x01F4u
#define Z8_SQ_G1_PICK_PAGE         0x01F5u
#define Z8_SQ_G1_PICK_ROWS         40u     /* 39 stock (0..38) + Row 39 S&Q (0x3011) */
#define Z8_SQ_G1_PICK_ITEM         0x3011u
#define Z8_SQ_G1_DISABLE_ITEM      0x3249u
#define Z8_SQ_G1_SLOT_COUNT        12u
#define Z8_SQ_G1_SETTING_BASE      UINT32_C(0x00001777)
#define Z8_SQ_G1_DISABLE_VAL       38u

#define Z8_SQ_BANK_SETTING_ID      UINT32_C(0x06001700) /* Custom Settings Bank 0..3 (A..D) */
#define Z8_SQ_F6_SETTING_ID        UINT32_C(0x02001775) /* f6 Release button to use dial (0/1) */
#define Z8_SQ_F6_TIMEOUT_TICKS     100u                 /* ~5.0s @ 50ms per tick */

/* Verified Z8 C3.11 Video File Type & per-codec Frame Rate setting IDs
 * (ROM 0x40570198 + table 0x42B22170 + Page 0x10C table 0x42B1FAE0). */
#define Z8_SQ_VIDEO_FILETYPE_ID    UINT32_C(0x06001206) /* 1=H264 8b, 2=H265 8b, 3=H265 10b, 4=PR422, 5=PRRAW, 6=N-RAW */
#define Z8_SQ_VIDEO_FPS_H264_ID    UINT32_C(0x07001203) /* file_type 1: H.264 8-bit */
#define Z8_SQ_VIDEO_SLOW_H264_ID   UINT32_C(0x07001204) /* file_type 1: 0=normal, 1=x4, 2=x5 stock slow-mo */
#define Z8_SQ_VIDEO_FPS_H265_8_ID  UINT32_C(0x0700124C) /* file_type 2: H.265 8-bit */
#define Z8_SQ_VIDEO_FPS_H265_10_ID UINT32_C(0x0700124E) /* file_type 3: H.265 10-bit */
#define Z8_SQ_VIDEO_FPS_PR422_ID   UINT32_C(0x07001250) /* file_type 4: ProRes 422 HQ 10-bit */
#define Z8_SQ_VIDEO_FPS_PRRAW_ID   UINT32_C(0x0500125D) /* file_type 5: ProRes RAW HQ 12-bit */
#define Z8_SQ_VIDEO_FPS_NRAW_ID    UINT32_C(0x0500125C) /* file_type 6: N-RAW 12-bit */

#define Z8_SQ_MASK_ALL             UINT32_C(0x0FFF)     /* All 12 Z8SqMode bits */
#define Z8_SQ_MASK_BASE            UINT32_C(0x0FC1)     /* Off (bit 0) + Fast 2x..30x (bits 6..11) */
#define Z8_SQ_MASK_SLOW_ALL        UINT32_C(0x003E)     /* Slow 24p..60p (bits 1..5) */

enum Z8SqMode {
    Z8_SQ_MODE_OFF      = 0u,
    Z8_SQ_MODE_SLOW_24P = 1u,  /* -> 23.976 fps (24000/1001) */
    Z8_SQ_MODE_SLOW_25P = 2u,  /* -> 25.000 fps (25000/1000) */
    Z8_SQ_MODE_SLOW_30P = 3u,  /* -> 29.970 fps (30000/1001) */
    Z8_SQ_MODE_SLOW_50P = 4u,  /* -> 50.000 fps (50000/1000) */
    Z8_SQ_MODE_SLOW_60P = 5u,  /* -> 59.940 fps (60000/1001) */
    Z8_SQ_MODE_FAST_2X  = 6u,  /* 2x  (keep 1 of 2 ISP frames) */
    Z8_SQ_MODE_FAST_4X  = 7u,  /* 4x  (keep 1 of 4 ISP frames) */
    Z8_SQ_MODE_FAST_8X  = 8u,  /* 8x  (keep 1 of 8 ISP frames) */
    Z8_SQ_MODE_FAST_12X = 9u,  /* 12x (keep 1 of 12 ISP frames) */
    Z8_SQ_MODE_FAST_24X = 10u, /* 24x (keep 1 of 24 ISP frames) */
    Z8_SQ_MODE_FAST_30X = 11u, /* 30x (keep 1 of 30 ISP frames) */
    Z8_SQ_MODE_COUNT    = 12u
};

/* Descriptor for each of the 16 dial-capable body buttons in Nikon g2 (Page 0x1F6) */
typedef struct {
    uint16_t    row_idx;    /* Page 0x1F6 row index (0..25) */
    uint16_t    item_id;    /* Page 0x1F6 widget/row item_id */
    uint32_t    setting_id; /* Nikon NVRAM setting ID */
    uint32_t    word_idx;   /* decoded_words index (0..2) */
    uint32_t    bit_mask;   /* decoded_words bitmask */
    uint16_t    dial_bmp;   /* Stock [Btn+Dial] left BMP ID on Page 0x1F6 */
    uint16_t    pad;
    const char *short_name; /* Compact ASCII label for diagnostics (e.g. "Fn2") */
} Z8SqG2BtnInfo;

/* 32-byte dual-slot CRC32 persisted config v2 (FENESTRA\SQ0.CFG / SQ1.CFG) */
typedef struct {
    uint32_t magic;            /* +0x00: 'ZSQ1' */
    uint16_t version;          /* +0x04: 2 (v1 auto-migrated on load) */
    uint16_t bytes;            /* +0x06: 32 */
    uint32_t seq;              /* +0x08 */
    uint32_t crc32;            /* +0x0C */
    uint8_t  mode;             /* +0x10: Z8_SQ_MODE_* */
    uint8_t  mute_on;          /* +0x11: 0 or 1 */
    uint8_t  master_on;        /* +0x12: 0 or 1 (default 1, like LUT master_on) */
    uint8_t  reserved0;        /* +0x13: 0 */
    uint16_t g1_slot_mask;     /* +0x14: Video i-menu slots 0..11 bound via g1 */
    uint16_t reserved1;        /* +0x16: 0 */
    uint16_t g2_btn_mask[4];   /* +0x18..+0x1F: per Custom Bank A..D bitmask of 16 g2 buttons */
} ExtSqCfg;
_Static_assert(sizeof(ExtSqCfg) == EXT_SQ_CFG_BYTES, "ExtSqCfg must be 32 B");

/* 208-byte fixed boot-cleared EL1 runtime + telemetry block at 0xA1171B800.
 * Offsets +0x00..+0x8F are 100% ABI-preserved from C 4.15; new fields append at +0x90. */
typedef struct {
    uint32_t magic;              /* +0x00: EXT_SQ_CFG_MAGIC ('ZSQ1') */
    uint32_t mode;               /* +0x04: Z8_SQ_MODE_* */
    uint32_t mute_on;            /* +0x08: 0 or 1 */
    uint32_t hotkey;             /* +0x0C: diagnostic mirror of g2_btn_mask[active_bank] */
    uint32_t active_mode;        /* +0x10: latched mode for active/last rec session */
    uint32_t active_stride;      /* +0x14: latched ISP decimation stride (1 or 2..30) */
    uint32_t hotkey_prev;        /* +0x18: previous raw bound g2 button bitmask */
    uint32_t hotkey_latch;       /* +0x1C: 1 while suppressing bound g2 button until release (f6 cancel) */
    uint32_t sessions;           /* +0x20: S&Q recording sessions started */
    uint32_t vui_patched;        /* +0x24: Wave5 SPS VUI overrides applied */
    uint32_t audio_muted;        /* +0x28: audio-track mutes applied */
    uint32_t isp_seen;           /* +0x2C: ISP frames seen in current/last session */
    uint32_t isp_kept;           /* +0x30: ISP frames kept & sent to Wave5 */
    uint32_t isp_dropped;        /* +0x34: ISP frames dropped by undercrank gate */
    uint32_t w5_padded;          /* +0x38: clean 4-frame tail pads on stop */
    uint32_t hotkey_cycles;      /* +0x3C: g2 Press+Dial S&Q preset switches performed */
    uint32_t last_cap_num;       /* +0x40: last session capture fps_num */
    uint32_t last_cap_den;       /* +0x44: last session capture fps_den */
    uint32_t last_out_num;       /* +0x48: last session output fps_num */
    uint32_t last_out_den;       /* +0x4C: last session output fps_den */
    uint32_t last_w;             /* +0x50: last session video width */
    uint32_t last_h;             /* +0x54: last session video height */
    uint32_t last_codec;         /* +0x58: last session codec id */
    uint32_t imenu_on;           /* +0x5C: diagnostic mirror (g1_slot_mask != 0) */
    uint32_t dial_used;          /* +0x60: 1 if Main/Sub dial turned during current g2 hold */
    uint32_t dial_steps;         /* +0x64: total dial steps (g2+Dial + Video i-menu dial) */
    uint32_t imenu_hits;         /* +0x68: total Video i-menu S&Q switches (OK + dial) */
    uint32_t imenu_redraw_req;   /* +0x6C: atomic flag: redraw Video i-menu tiles + banner */
    uint32_t ok_prev;            /* +0x70: previous raw OK button state in Video i-menu */
    uint32_t ok_latch;           /* +0x74: 1 while suppressing stock OK on Video i-menu S&Q slot */
    uint32_t imenu_banner_lo;    /* +0x78: low 32b of banner widget pointer on Page 0x5D8 */
    uint32_t imenu_banner_hi;    /* +0x7C: high 32b of banner widget pointer on Page 0x5D8 */
    uint32_t rec_lock_active;    /* +0x80: 1 while REC locks UI orientation */
    uint32_t rec_lock_pose;      /* +0x84: latched start-of-REC pose (0=land, 1=90CW, 2=270CCW) */
    uint32_t rec_orient_blocked; /* +0x88: count of mid-REC 0x4038D510 UI flips suppressed */
    uint32_t isp_seen_b;         /* +0x8C: Pipeline B (ProRes/N-RAW) independent ISP frame counter */
    /* --- C 4.16 Native g2 / g1 / Video Menu extensions (+0x90..+0xCF) --- */
    uint32_t master_on;          /* +0x90: 0=Off (dormant), 1=On (default) */
    uint32_t g1_slot_mask;       /* +0x94: bitmask of Video i-menu slots 0..11 bound via g1 */
    uint32_t g2_btn_mask[4];     /* +0x98..+0xA7: per-bank (A/B/C/D) bitmask of 16 g2 buttons */
    uint32_t active_bank;        /* +0xA8: cached Custom Settings Bank (0..3) from 0x06001700 */
    uint32_t f6_on;              /* +0xAC: cached f6 Release button to use dial (0/1) from 0x02001775 */
    uint32_t dial_ui_active;     /* +0xB0: 1 while g2 btn held OR f6 latched (shows yellow OSD/OFF pill) */
    uint32_t f6_latch_active;    /* +0xB4: 1 while f6 release-to-use-dial latch is armed */
    uint32_t f6_latch_ticks;     /* +0xB8: countdown ticks (~5s = 100 ticks @ 50ms) */
    uint32_t held_btn_mask;      /* +0xBC: bitmask of currently latched g2 buttons (bits 0..15) */
    uint64_t sq_video_ui_ctx;    /* +0xC0: heap SqVideoUiCtx* for native Video Shooting Menu Page 0x551 */
    uint64_t g_sync_last_us;     /* +0xC8: timestamp (us) of last periodic bank/f6/NVRAM sync */
    /* --- r104 TV-standard & capture-FPS coupled S&Q restriction (+0xD0..+0xD7) --- */
    uint32_t valid_mode_mask;    /* +0xD0: 12-bit mask of legal Z8SqMode bits (0 -> 0x0FFF fail-safe) */
    uint32_t cached_cap_fps;     /* +0xD4: cached capture FPS {0, 24, 25, 30, 50, 60, 100, 120} */
} Z8SqRuntimeState;
_Static_assert(sizeof(Z8SqRuntimeState) == 216u, "Z8SqRuntimeState must be 216 B");
_Static_assert(sizeof(Z8SqRuntimeState) <= 256u, "Z8SqRuntimeState must fit in 256 B slot");
_Static_assert(offsetof(Z8SqRuntimeState, isp_seen_b) == 0x8Cu, "C4.15 ABI preserved");
_Static_assert(offsetof(Z8SqRuntimeState, master_on) == 0x90u, "C4.16 extension offset");
_Static_assert(offsetof(Z8SqRuntimeState, valid_mode_mask) == 0xD0u, "r104 extension offset");
_Static_assert(offsetof(Z8SqRuntimeState, cached_cap_fps) == 0xD4u, "r104 extension offset");

#ifdef V71R7_HOST_TEST
extern Z8SqRuntimeState z8_sq_host_state;
static inline volatile Z8SqRuntimeState *z8_sq_state(void) {
    return &z8_sq_host_state;
}
#else
static inline volatile Z8SqRuntimeState *z8_sq_state(void) {
    return (volatile Z8SqRuntimeState *)(uintptr_t)Z8_NF_SQ_STATE_VA;
}
#endif

/* Pure config codec & math helpers (also host ASan/UBSan unit-tested!) */
void     ext_sq_cfg_default(ExtSqCfg *c);
void     ext_sq_cfg_finalize(ExtSqCfg *c, uint32_t seq);
int      ext_sq_cfg_valid(const ExtSqCfg *c);
int      ext_sq_cfg_decode_compat(const void *raw32, ExtSqCfg *out);
int      z8_sq_mode_is_slow(uint32_t mode);
int      z8_sq_mode_is_fast(uint32_t mode);
uint32_t z8_sq_mode_stride(uint32_t mode);
int      z8_sq_mode_target_fps(uint32_t mode, uint32_t *num_out, uint32_t *den_out);
uint32_t z8_sq_fps_enum_to_cap_fps(uint32_t fps_enum);
uint32_t z8_sq_valid_mask_for_cap_fps(uint32_t cap_fps);
uint32_t z8_sq_clamp_mode(uint32_t mode, uint32_t valid_mask);

/* Native g2/g1 button table & runtime state control */
int                   z8_sq_is_enabled(void);
int                   z8_sq_g2_find_by_row(uint32_t row_idx);
const Z8SqG2BtnInfo  *z8_sq_g2_btn_info(uint32_t g2_bit);
void                  z8_sq_runtime_apply_v2(const ExtSqCfg *cfg);
void                  z8_sq_runtime_set_master(uint32_t master_on);
void                  z8_sq_runtime_set_mode_mute(uint32_t mode, uint32_t mute_on);
void                  z8_sq_runtime_set_g2_binding(uint32_t bank, uint32_t g2_bit, int bind);
void                  z8_sq_runtime_set_g1_binding(uint32_t slot, int bind);
void                  z8_sq_sync_native_state(void);
void                  z8_sq_runtime_reset_dormant(void);

/* Video-Mode OSD interface (called from live_ui.c) */
uint32_t z8_sq_osd_status(void);
uint32_t z8_sq_effective_orient(void);
uint32_t z8_sq_osd_pose_rot(uint32_t vw, uint32_t vh);
void     z8_sq_osd_compose_rgba(uint32_t sq_status, uint8_t *rgba_out);
void     z8_sq_osd_compose_rotated_rgba(uint32_t sq_status, uint32_t rot_mode, uint8_t *rgba_out);
void     z8_sq_imenu_poll_redraw(void);

/* C hook handlers (invoked from sq_hooks.S) */
void     sq_on_muxer_open(uint8_t *mux_param, const uint8_t *enc_row, const uint8_t *mov_cfg);
void     sq_on_vui_setup(uint8_t *w5_param, const uint8_t *enc_row);
uint32_t sq_on_audio_mute(uint32_t orig_audio_fmt);
uint32_t sq_on_isp_frame(void);
uint32_t sq_on_w5_tail_pad(void);
void     sq_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words);

/* Pipeline B (ProRes 422 HQ / ProRes RAW HQ / N-RAW), NCTG 0x0016/0x0017 & Playback Fix */
void     sq_on_muxer_open_b(uint8_t *mux_param_b, const uint8_t *mov_cfg_b);
void     sq_on_audio_mute_ptr(uint32_t *fmt_ptr);
uint32_t sq_on_isp_frame_b(void);
void     sq_on_nctg_fps(uint8_t *nctg_fps_pair);
void     sq_on_pb_cfg_fix(uint8_t *play_cfg);
uint32_t sq_pb_group_resolve(uint32_t stock_group, uint32_t safe_bypass,
                             uint32_t play_codec, uint32_t mp4_codec,
                             uint32_t mp4_w, uint32_t mp4_h,
                             uint32_t mp4_ctts_state);
uint32_t sq_on_pb_group_fix(uint32_t stock_group);

/* Video i-menu (Page 0x5D8 / 0x61F) Hooks 7..11, 23 + REC UI Orient Lock Hook 12 + g2/g1 Hooks 17..18 */
int            z8_sq_is_imenu_page_id(uint32_t page_id);
uint32_t       sq_imenu_override_disable(uint32_t orig_disable, uint32_t mode_id, uint32_t slot_idx);
uint32_t       sq_imenu_override_tile_bmp(uint32_t slot_idx);
uint32_t       sq_imenu_override_banner_text(uint32_t orig_text_id, void *banner_widget);
uint32_t       sq_imenu_on_activate(void);
const uint8_t *sq_bmp_lookup(uint32_t bmp_id, uint32_t *size_out);
uint32_t       sq_on_ui_pose_update_block(void);
uint32_t       sq_g2_override_focus_text(uint32_t orig_text_id, uint32_t btn_row_idx);
uint32_t       sq_g1_override_banner_text(uint32_t orig_text_id, void *page);

#endif /* Z8_SQ_ENGINE_H */
