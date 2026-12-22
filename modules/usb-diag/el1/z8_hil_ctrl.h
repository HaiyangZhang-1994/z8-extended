/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C 3.11 Pure-EL1 Hands-Free USB HIL Controller, Virtual Key/Dial Injector,
 * High-Speed 0x95E4 Bulk Card Stager, Native Firmware Update Sequencer & USB UI Unblock.
 *
 * State block in boot-cleared DRAM @ 0x0A11724400..0x0A117244FF (exact 256 B, 'HIL1').
 *
 * Hard Pure-EL1 safety invariants:
 *   - 0 writable .data/.bss globals in ROM
 *   - 0 FP / 0 SIMD / 0 Q-spills (-mgeneral-regs-only -mstrict-align -Oz)
 *   - 0 ARMv8.2+ / 0 LL/SC in HIL state machine (lock-free SPSC acquire/release only)
 *   - 0 bytes DRAM/heap active under SAFE.FLAG / No-Card Safe Bypass
 *   - Arbitrary raw RAM writes remain 100% rejected
 *   - Mandatory <= 15.0 s hardware timer cutoff on virtual shutter/button holds
 *   - Instant physical MENU/Play abort of all virtual holds & active sequences
 *   - Native Nikon battery + CRC-HQX + single-file ProprietyCheck before GUI FW update
 */
#ifndef Z8_HIL_CTRL_H
#define Z8_HIL_CTRL_H

#include <stddef.h>
#include <stdint.h>

#if defined(V71R7_HOST_TEST) && !defined(Z8_USB_DEBUG_HOST_TEST)
#define Z8_USB_DEBUG_HOST_TEST 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed Zero-Collision DRAM Placement (256 B @ 0x0A11724400..0x0A117244FF) */
#define Z8_HIL_CTRL_VA              UINT64_C(0x0A11724400)
#define Z8_HIL_CTRL_MAGIC           UINT32_C(0x314C4948) /* 'HIL1' */
#define Z8_HIL_CTRL_VERSION         1u

/* Hard safety ceiling on any virtual key/shutter hold (15.0 seconds) */
#define Z8_HIL_MAX_HOLD_MS          15000u
#define Z8_HIL_RING_BYTES           65536u   /* Minimum fallback SPSC ring (64 KiB) */
#define Z8_HIL_RING_MAX_BYTES       2097152u /* Preferred SPSC ring (2 MiB) */
#define Z8_HIL_BULK_CHUNK_MAX       1048576u /* 1 MiB max single USB 3.2 bulk write chunk */
#define Z8_HIL_CARD_IO_CHUNK        524288u  /* 512 KiB max single CFexpress/SD DMA read/write */
#define Z8_HIL_BOUNCE_BYTES         4096u    /* 4 KiB 64B-aligned bounce for unaligned offsets */

/* NF_PTP_OP_HIL_CTRL (op 10) sub-operations */
enum Z8HilSubOp {
    Z8_HIL_SUB_PING            = 0u,  /* 96 B live camera/menu/AF/trace/staging telemetry */
    Z8_HIL_SUB_VIRTUAL_KEY     = 1u,  /* Hold virtual S1/AF-ON/S2/MENU/Play/OK/D-pad/dials */
    Z8_HIL_SUB_SET_AI_MODE     = 2u,  /* Instant Stock<->Extended & FacePrio mode switch */
    Z8_HIL_SUB_TUNE_PARAMS     = 3u,  /* Zero-flash DRAM hot-override of ZSP1/AFB1/ZFP1 */
    Z8_HIL_SUB_TRACE_CTRL      = 4u,  /* Arm/disarm/finalize L2T1 & AFT1 in RAM */
    Z8_HIL_SUB_SEQ_START       = 5u,  /* Start/abort GOTO_LIVEVIEW, PLAY_IDLE or FW_UPDATE */
    Z8_HIL_SUB_FILE_BEGIN      = 6u,  /* Begin chunked/bulk file upload to card */
    Z8_HIL_SUB_FILE_CHUNK      = 7u,  /* Append <=992 B chunk into SPSC ring (legacy fallback) */
    Z8_HIL_SUB_FILE_COMMIT     = 8u,  /* Flush, readback CRC32 verify & atomic rename commit */
    Z8_HIL_SUB_VERIFY_FW       = 9u,  /* Verify staged Z_8_XXXX.BIN + optional auto-FWUP */
    Z8_HIL_SUB_CLEAN_FW        = 10u, /* Remove stale Z_8_*.BIN / HILSTAGE.TMP on card */
    Z8_HIL_SUB_SET_CAM_SETTING = 11u, /* Switch Nikon Photo/Video Subject Detection */
    Z8_HIL_SUB_SET_LIVE_MODE   = 12u, /* Switch Live Photo on/off, mute, pb_key, dir */
    Z8_HIL_SUB_CV_THRESH       = 13u, /* Live ARM CV threshold table & SubjectDb gate */
    Z8_HIL_SUB_FILE_ABORT      = 15u  /* Abort staged upload only; never delete firmware */
};

/* Validated Nikon Z8 Main FW update slot ID (0x41025904: cmp w0, #0x0D) */
#define Z8_HIL_FW_SLOT_MAIN_Z8        13u

/* Flags for Z8_HIL_SUB_SET_LIVE_MODE */
#define Z8_HIL_LIVE_APPLY_CFG         (1u << 0)
#define Z8_HIL_LIVE_APPLY_STORAGE     (1u << 1)

/* Validated Nikon Z8 SettingDatabase IDs for Z8_HIL_SUB_SET_CAM_SETTING */
#define Z8_HIL_CAMSET_APPLY_PHOTO_SD  (1u << 0)
#define Z8_HIL_CAMSET_APPLY_VIDEO_SD  (1u << 1)
#define Z8_SET_ID_PHOTO_SUBJ_DETECT   UINT32_C(0x0060069A) /* -> 0x0A03D48520 (0..6) */
#define Z8_SET_ID_VIDEO_SUBJ_DETECT   UINT32_C(0x00601254) /* -> 0x0A03D5C25C (0..6) */

/* Flags for Z8_HIL_SUB_SET_AI_MODE */
#define Z8_HIL_AIMODE_APPLY_AF        (1u << 0)
#define Z8_HIL_AIMODE_APPLY_FP        (1u << 1)
#define Z8_HIL_AIMODE_PERSIST_CARD    (1u << 2)
#define Z8_HIL_AIMODE_QUIESCE_AF      (1u << 3)
#define Z8_HIL_AIMODE_RESET_TRACK     (1u << 4)

/* Field-enable bitmask for Z8_HIL_SUB_TUNE_PARAMS */
#define Z8_HIL_TUNE_POL_HYST          (1u << 0)
#define Z8_HIL_TUNE_POL_CONFIRM       (1u << 1)
#define Z8_HIL_TUNE_POL_COAST         (1u << 2)
#define Z8_HIL_TUNE_POL_PAN           (1u << 3)
#define Z8_HIL_TUNE_POL_PART_DOWN     (1u << 4)
#define Z8_HIL_TUNE_POL_DEPTH_JUMP    (1u << 5)
#define Z8_HIL_TUNE_POL_FEAT_MASK     (1u << 6)
#define Z8_HIL_TUNE_B1_SHRINKS        (1u << 7)
#define Z8_HIL_TUNE_B1_DEPTH_GAP      (1u << 8)
#define Z8_HIL_TUNE_B1_MIN_ROI        (1u << 9)
#define Z8_HIL_TUNE_B1_COAST_US       (1u << 10)
#define Z8_HIL_TUNE_B1_FEAT_MASK      (1u << 11)
#define Z8_HIL_TUNE_B1_SHADOW         (1u << 12)
#define Z8_HIL_TUNE_FP_THRESH         (1u << 13)
#define Z8_HIL_TUNE_FP_HYST           (1u << 14)

/* Automated UI sequencer commands & states */
enum Z8HilSeqCmd {
    Z8_HIL_SEQ_NONE          = 0u,
    Z8_HIL_SEQ_GOTO_LIVEVIEW = 1u,
    Z8_HIL_SEQ_FW_UPDATE     = 2u,
    Z8_HIL_SEQ_PLAY_IDLE     = 3u,
    Z8_HIL_SEQ_FW_PREVIEW    = 4u,
    Z8_HIL_SEQ_FW_IDLE       = 5u
};

enum Z8HilSeqState {
    Z8_HIL_SEQ_ST_IDLE       = 0u,
    Z8_HIL_SEQ_ST_RUNNING    = 1u,
    Z8_HIL_SEQ_ST_DONE       = 2u,
    Z8_HIL_SEQ_ST_ABORTED    = 3u,
    Z8_HIL_SEQ_ST_ERROR      = 4u
};

enum Z8HilErrCode {
    Z8_HIL_ERR_NONE          = 0u,
    Z8_HIL_ERR_SAFE_BYPASS   = 1u,
    Z8_HIL_ERR_LOW_BATTERY   = 2u,
    Z8_HIL_ERR_FW_PRECHECK   = 3u,
    Z8_HIL_ERR_NO_UPDATE_ROW = 4u,
    Z8_HIL_ERR_SEQ_TIMEOUT   = 5u,
    Z8_HIL_ERR_ALLOC_FAIL    = 6u,
    Z8_HIL_ERR_CARD_OPEN     = 7u,
    Z8_HIL_ERR_CARD_WRITE    = 8u,
    Z8_HIL_ERR_CARD_READ     = 9u,
    Z8_HIL_ERR_CRC_MISMATCH  = 10u,
    Z8_HIL_ERR_SIZE_MISMATCH = 11u,
    Z8_HIL_ERR_RENAME_FAIL   = 12u,
    Z8_HIL_ERR_BAD_NAME      = 13u
};

/* Async CPU2 card worker state */
enum Z8HilFileState {
    Z8_HIL_FILE_IDLE         = 0u,
    Z8_HIL_FILE_OPENING      = 1u,
    Z8_HIL_FILE_STREAMING    = 2u,
    Z8_HIL_FILE_COMMITTING   = 3u,
    Z8_HIL_FILE_VERIFYING    = 4u,
    Z8_HIL_FILE_CLEANING     = 5u,
    Z8_HIL_FILE_DONE         = 6u,
    Z8_HIL_FILE_ERROR        = 7u
};

/* Exact 256-byte boot-cleared DRAM control block @ 0x0A11724400 */
typedef struct Z8HilCtrlState {
    /* 0x00..0x3F (64 B): Identity & Virtual Key / Shutter Engine */
    uint32_t magic;                 /* +0x00: 'HIL1' (0x314C4948) */
    uint32_t version;               /* +0x04: 1 */
    uint64_t vkey_expire_us;        /* +0x08: monotonic us cutoff (<= now + 15.0 s) */
    uint32_t vkey_active;           /* +0x10: 1 while virtual keys active */
    uint32_t vkey_w0;               /* +0x14: decoded_words[0] OR mask (S1/S2/AF-ON/DPad) */
    uint32_t vkey_w1;               /* +0x18: decoded_words[1] OR mask (MENU/Play/OK-J) */
    uint32_t vkey_w2;               /* +0x1C: decoded_words[2] OR mask (DISP/Fn2/Fn3) */
    int16_t  vkey_dial_main;        /* +0x20: one-shot decoded_words[4] delta */
    int16_t  vkey_dial_sub;         /* +0x22: one-shot decoded_words[5] delta */
    uint32_t vkey_dial_gen;         /* +0x24: incremented by requester */
    uint32_t vkey_dial_ack;         /* +0x28: updated by key hook / worker */
    uint32_t vkey_inject_frames;    /* +0x2C: total key-scan ticks injected */
    uint32_t vkey_auto_releases;    /* +0x30: watchdog expiry releases */
    uint32_t vkey_manual_aborts;    /* +0x34: physical MENU/Play safety aborts */
    uint32_t ptp_cmds_ok;           /* +0x38: total HIL_CTRL RPCs handled */
    uint32_t tune_generations;      /* +0x3C: live DRAM tune counter */

    /* 0x40..0x7F (64 B): Non-Blocking Auto-Menu & Auto-Update Sequencer */
    uint32_t seq_req_gen;           /* +0x40: SPSC request gen from PTP */
    uint32_t seq_ack_gen;           /* +0x44: SPSC ack gen from CPU2 worker */
    uint32_t seq_req_cmd;           /* +0x48: Z8_HIL_SEQ_* requested */
    uint32_t seq_active_cmd;        /* +0x4C: currently executing Z8_HIL_SEQ_* */
    uint32_t seq_state;             /* +0x50: Z8_HIL_SEQ_ST_* */
    uint32_t seq_err;               /* +0x54: Z8_HIL_ERR_* */
    uint32_t seq_step_count;        /* +0x58: navigation pulses emitted */
    uint32_t seq_subphase;          /* +0x5C: internal sub-state */
    uint64_t seq_next_step_us;      /* +0x60: earliest us for next key pulse */
    uint32_t last_menu_page;        /* +0x68: cached menu page_id */
    uint16_t last_menu_sel;         /* +0x6C: cached raw_selected */
    uint16_t last_menu_cnt;         /* +0x6E: cached row count */
    uint32_t fw_battery_ok;         /* +0x70: last CheckBattery() result */
    uint16_t fw_check_count;        /* +0x74: last GetProprietyCheck file count */
    uint16_t fw_check_type;         /* +0x76: last GetProprietyCheck type */
    uint32_t trace_ops_count;       /* +0x78: trace arm/disarm counter */
    uint16_t reserved_7c;
    uint8_t  file_producer;
    uint8_t  file_reset;

    /* 0x80..0xFF (128 B): Streaming Card Stager & CRC32 Verifier SPSC Mailbox */
    uint64_t file_ctx_va;           /* +0x80: heap Z8HilFileCtx* (0 when idle) */
    uint32_t file_req_gen;          /* +0x88: SPSC request gen */
    uint32_t file_ack_gen;          /* +0x8C: SPSC ack gen from CPU2 */
    uint32_t file_req_op;           /* +0x90: requested Z8HilSubOp */
    uint32_t file_state;            /* +0x94: Z8_HIL_FILE_* */
    uint32_t file_err;              /* +0x98: Z8_HIL_ERR_* */
    uint32_t file_flags;            /* +0x9C: bit0=root_path, bit1=is_fw_bin, bit2=auto_fwup */
    uint32_t file_expected_bytes;   /* +0xA0: expected total file size */
    uint32_t file_expected_crc32;   /* +0xA4: expected IEEE CRC32 */
    uint32_t file_ring_wr;          /* +0xA8: SPSC byte write offset (PTP producer) */
    uint32_t file_ring_rd;          /* +0xAC: SPSC byte read offset (CPU2 consumer) */
    uint32_t file_bytes_done;       /* +0xB0: bytes written or verified so far */
    uint32_t file_actual_crc32;     /* +0xB4: computed IEEE CRC32 */
    char     file_drive;            /* +0xB8: 'A' or 'B' */
    char     file_name[39];         /* +0xB9..+0xDF: sanitized relative filename */
    uint32_t vkey_req_gen;          /* +0xE0: SPSC push/release gen */
    uint32_t vkey_ack_gen;          /* +0xE4: SPSC ack gen from CPU2 KeyMgr pusher */
    uint32_t vkey_pushed_w0;        /* +0xE8: w0 mask currently latched in KeyMgr */
    uint32_t vkey_pushed_w1;        /* +0xEC: w1 mask currently latched in KeyMgr */
    uint32_t vkey_pushed_w2;        /* +0xF0: w2 mask currently latched in KeyMgr */
    uint32_t vkey_pushed_flag;      /* +0xF4: 1 while KeyMgr holds virtual key bits */
    uint32_t reserved_tail[2];      /* +0xF8..+0xFF */
} Z8HilCtrlState;

_Static_assert(sizeof(Z8HilCtrlState) == 256u, "Z8HilCtrlState must be exact 256 B");
_Static_assert(offsetof(Z8HilCtrlState, vkey_expire_us)   == 0x08u, "vkey_expire_us 8B aligned");
_Static_assert(offsetof(Z8HilCtrlState, seq_req_gen)      == 0x40u, "seq_req_gen +0x40");
_Static_assert(offsetof(Z8HilCtrlState, seq_next_step_us) == 0x60u, "seq_next_step_us 8B aligned");
_Static_assert(offsetof(Z8HilCtrlState, file_ctx_va)      == 0x80u, "file_ctx_va 8B aligned");
_Static_assert(offsetof(Z8HilCtrlState, vkey_req_gen)     == 0xE0u, "vkey_req_gen +0xE0");
_Static_assert(offsetof(Z8HilCtrlState, reserved_tail)    == 0xF8u, "reserved_tail +0xF8");

/* Public EL1 & Host Entry Points */
volatile Z8HilCtrlState *z8_hil_state(void);
void     z8_hil_reset_dormant(void);
void     z8_hil_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words);
void     z8_hil_worker_step(char active_drv);
uint32_t z8_hil_ptp_handle(const uint8_t *in, uint32_t bytes, uint8_t *out, uint32_t *count);
uint32_t z8_hil_bulk_append(uint32_t offset, uint32_t chunk_len,
                            const uint8_t *src, uint32_t expected_crc);
int      z8_hil_file_busy(void);
int      z8_hil_storage_active(void);

/* USB-Connected UI & Recording Unblock Hooks:
 *   - Page 0x2E0 Firmware Update (0x403AC448)
 *   - Playback PLAY button & 5 sub-view overlays (0x403F8A64, 0x406182CC..0x406185D8)
 *   - Movie Recording over USB MTP/PTP (0x40D3181C & 0x40D42654, preserving UVC/Host/MTP locks) */
uint32_t z8_usb_unblock_fwup_usb_check(void);
uint32_t z8_usb_unblock_pb_ok(void);
uint32_t z8_usb_unblock_pb_subview_usb(void);
uint32_t z8_usb_unblock_movie_rec_ok(void);
uint32_t z8_usb_unblock_movie_rec_usb_mode(void);

#ifdef Z8_USB_DEBUG_HOST_TEST
typedef struct Z8HilHostEnv {
    uint64_t now_us;
    uint32_t build_id;
    uint32_t in_liveview;
    uint32_t af_in_focus;
    uint32_t menu_page_id;
    uint16_t menu_raw_sel;
    uint16_t menu_row_cnt;
    uint32_t battery_ok;
    uint16_t fw_check_count;
    uint16_t fw_check_type;
    uint32_t photo_subj_detect;
    uint32_t video_subj_detect;
    uint8_t  live_req;
    uint8_t  live_mute;
    uint8_t  live_pb_key;
    uint8_t  live_storage;
    uint32_t keymgr_words[11];
    uint32_t keymgr_post_count;
    /* Simulated USB/PTP state for host unit tests of USB-unblock hooks */
    uint32_t usb_connected;
    uint32_t usb_mode;           /* 0=disconnected, 1=MTP/PTP, 2=UVC/Webcam */
    uint32_t usb_ptp_host_mode;
    uint32_t usb_accessory_mode;
    uint32_t usb_mtp_delete_active;
    uint32_t usb_mtp_busy;
    uint32_t usb_quiesced;
    /* Simulated card filesystem callbacks */
    int (*card_write_file)(const char *path, const uint8_t *data, uint32_t len);
    int (*card_read_file)(const char *path, uint8_t *dst, uint32_t cap, uint32_t *got);
    int (*card_remove_glob_fw)(char drv, const char *keep_name);
    int (*card_rename)(const char *from, const char *to);
} Z8HilHostEnv;

void     z8_hil_host_set_env(Z8HilHostEnv *env);
void     z8_hil_host_set_ring_cap(uint32_t max_ring_bytes);
uint32_t z8_hil_host_shutter_s1_state(void);
uint32_t z8_hil_host_shutter_s2_state(void);
uint32_t z8_hil_host_shutter_s1_edges(void);
uint32_t z8_hil_host_shutter_s2_edges(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_HIL_CTRL_H */
