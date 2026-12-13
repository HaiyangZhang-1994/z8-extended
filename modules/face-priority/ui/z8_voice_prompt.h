/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1)
 * Voice-Guided On-Camera Face Enrollment Prompt Engine (VOICE.BIN + AudioApplicationService).
 *
 * HARD INVARIANTS:
 *   - 0 writable .data / .bss globals in ROM (all state lives in caller-owned Z8VoiceCtx).
 *   - 0 floating-point instructions, 0 SIMD / Q-spills (-mgeneral-regs-only -mstrict-align).
 *   - 0 ARMv8.2+ instructions (Cortex-A53 ARMv8.0-A), 0 Split LL/SC.
 *   - 0 card/file I/O inside this module (caller loads VOICE.BIN on CPU2 worker thread).
 *   - Reuses Nikon pre-allocated PB_AUDIO_RING (0x0A031F8BB8, 5 x 192,000 B = 960,000 B <= 1,000,000 B).
 *   - Automatic LivePhoto audio conflict guard (PB_AUDIO_DRIVER == 5 suspend/restore).
 *   - Seamless AudioBeepPlay (0x40E31A44) fallback when VOICE.BIN absent or service busy.
 */
#ifndef Z8_VOICE_PROMPT_H
#define Z8_VOICE_PROMPT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. VOICE.BIN Compact Binary Format ('Z8VB', 16 kHz Mono 4-bit IMA-ADPCM)
 * ============================================================================ */

#define Z8_VOICE_BIN_MAGIC         UINT32_C(0x4256385A) /* 'Z8VB' */
#define Z8_VOICE_BIN_VERSION       2u
#define Z8_VOICE_SAMPLE_RATE_IN    16000u
#define Z8_VOICE_SAMPLE_RATE_OUT   48000u
#define Z8_VOICE_MAX_CLIPS         16u

/* r126 9 concise enrollment guidance clip IDs (0..8; VOICE.BIN version 2).
 * Bumping Z8_VOICE_BIN_VERSION to 2 ensures stale v1 16-clip packs on SD cards
 * are cleanly rejected (falling back to built-in v2 melodic PCM chimes) until
 * replaced with the r126 9-clip VOICE.BIN. */
#define Z8_VOICE_CLIP_FRONT        0u  /* 请拍摄正面 */
#define Z8_VOICE_CLIP_STEP1_OK     1u  /* 已采一张，可继续或按DISP保存 */
#define Z8_VOICE_CLIP_STEP2_OK     2u  /* 已采两张 */
#define Z8_VOICE_CLIP_DONE         3u  /* 人脸注册完成 */
#define Z8_VOICE_CLIP_SWITCH_AF    4u  /* 请切换自动或宽区域对焦 */
#define Z8_VOICE_CLIP_DUP_FACE     5u  /* 检测到已注册人脸 */
#define Z8_VOICE_CLIP_OCCLUDED     6u  /* 面部遮挡，请重试 */
#define Z8_VOICE_CLIP_WRONG_PERSON 7u  /* 与首次不符，请拍同一人 */
#define Z8_VOICE_CLIP_ADD_SIDE     8u  /* 请微转侧脸拍摄 */
#define Z8_VOICE_CLIP_COUNT        9u
#define Z8_VOICE_CLIP_NONE         0xFFu

/* Backward-compatible legacy macro aliases */
#define Z8_VOICE_CLIP_SIDE1        Z8_VOICE_CLIP_STEP1_OK
#define Z8_VOICE_CLIP_SIDE2        Z8_VOICE_CLIP_STEP2_OK
#define Z8_VOICE_CLIP_LEFT         Z8_VOICE_CLIP_STEP1_OK
#define Z8_VOICE_CLIP_RIGHT        Z8_VOICE_CLIP_STEP2_OK
#define Z8_VOICE_CLIP_MULTI_FACE   Z8_VOICE_CLIP_SWITCH_AF
#define Z8_VOICE_CLIP_TURN_SIDE    Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_TURN_OTHER   Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_TURN_LEFT    Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_TURN_RIGHT   Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_TURN_FRONT   Z8_VOICE_CLIP_FRONT
#define Z8_VOICE_CLIP_NEED_FOCUS   Z8_VOICE_CLIP_FRONT
#define Z8_VOICE_CLIP_TOO_FAR_BLUR Z8_VOICE_CLIP_OCCLUDED
#define Z8_VOICE_CLIP_WRONG_DIR    Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_TILT_UP      Z8_VOICE_CLIP_ADD_SIDE

_Static_assert(Z8_VOICE_CLIP_COUNT <= Z8_VOICE_MAX_CLIPS, "clip IDs must fit VOICE.BIN clip table");

/* User-configurable voice guidance mode (menu toggle: 语音 / 仅提示音 / 关闭) */
#define Z8_VOICE_MODE_VOICE        0u /* Mandarin TTS voice + auto beep fallback (DEFAULT) */
#define Z8_VOICE_MODE_BEEP_ONLY    1u /* Nikon native AudioBeepPlay only (1 beep / 2 beeps) */
#define Z8_VOICE_MODE_OFF          2u /* Silent */
#define Z8_VOICE_MODE_COUNT        3u

/* Nikon Z8 C3.11 verified AudioApplicationService & PB_AUDIO_RING constants */
#define Z8_AUDIO_SVC_POST_VA       UINT64_C(0x40D233D0)
#define Z8_AUDIO_BEEP_PLAY_VA      UINT64_C(0x40E31A44)
#define Z8_AUDIO_SETTING_GET_VA    UINT64_C(0x403EC398)
#define Z8_AUDIO_CONN_STATE_VA     UINT64_C(0x403DF4E4)
#define Z8_AUDIO_SETTING_VOL_ID    UINT32_C(0x02000110)

#define Z8_PB_AUDIO_SERVICE_VA     UINT64_C(0x0A031F8D28) /* 0 = idle, 2 = active */
#define Z8_PB_AUDIO_DRIVER_VA      UINT64_C(0x0A02D4CB48) /* 1 = idle, 5 = mic/LivePhoto */
#define Z8_PB_AUDIO_RING_VA        UINT64_C(0x0A031F8BB8) /* u64 fixed ring VA */
#define Z8_PB_AUDIO_CAPACITY_VA    UINT64_C(0x0A031F8BC0) /* u32 capacity (1,000,000 B) */
#define Z8_SILENT_MODE_VA          UINT64_C(0x0A03BC7008) /* u8 != 0 when Silent Photo ON */

/* Free boot-cleared DRAM pointer slot for bare-metal callback ctx lookup (zero .bss!) */
#define Z8_VOICE_ACTIVE_CTX_VA     UINT64_C(0x0A11724BF0)

#define Z8_PB_AUDIO_BLOCK_BYTES    192000u /* 1.0 s @ 48 kHz stereo s16 (<= 262,144 B DMA limit) */
#define Z8_PB_AUDIO_BLOCKS         5u
#define Z8_PB_AUDIO_RING_BYTES     (Z8_PB_AUDIO_BLOCK_BYTES * Z8_PB_AUDIO_BLOCKS) /* 960,000 B */
#define Z8_PB_AUDIO_PLAY_BYTES     768000u /* <= 4.0 s PCM + >= 1.0 s zero tail */
#define Z8_PB_AUDIO_MAX_IN_SAMPLES (Z8_PB_AUDIO_PLAY_BYTES / 12u) /* 64,000 @ 16 kHz */

/* AudioApplicationService message IDs (silicon-verified on Z8 C3.11) */
#define Z8_AUDIO_MSG_OPEN          UINT32_C(0x43180014)
#define Z8_AUDIO_MSG_START         UINT32_C(0x43180015)
#define Z8_AUDIO_MSG_STOP          UINT32_C(0x43180016)
#define Z8_AUDIO_MSG_OUTPUT        UINT32_C(0x43180017)
#define Z8_AUDIO_MSG_RING          UINT32_C(0x4318001A)
#define Z8_AUDIO_MSG_BLOCK_DONE    UINT32_C(0x4318001B)

/* Async FSM stages */
#define Z8_VOICE_ST_IDLE           0u
#define Z8_VOICE_ST_WAIT_DRIVER    1u
#define Z8_VOICE_ST_OPENING        2u
#define Z8_VOICE_ST_SETTING_OUT    3u
#define Z8_VOICE_ST_SETTING_RING   4u
#define Z8_VOICE_ST_STARTING       5u
#define Z8_VOICE_ST_PLAYING        6u
#define Z8_VOICE_ST_STOPPING       7u
#define Z8_VOICE_ST_FAULT          8u

/* Timing constants (microseconds) */
#define Z8_VOICE_DRIVER_WAIT_US    UINT64_C(1500000) /* 1.5 s max wait for LivePhoto release */
#define Z8_VOICE_REPLY_TIMEOUT_US  UINT64_C(700000)  /* 700 ms reply watchdog */
#define Z8_VOICE_STOP_RETRY_US     UINT64_C(20000)   /* 20 ms stop retry cadence */
#define Z8_VOICE_DOUBLE_BEEP_US    UINT64_C(140000)  /* 140 ms spacing between double beeps */

#define Z8_VOICE_CTX_MAGIC         UINT32_C(0x4356385A) /* 'Z8VC' */

typedef struct z8_voice_bin_header {
    uint32_t magic;        /* +0x00: 'Z8VB' */
    uint16_t version;      /* +0x04: 2 (r126 9-clip format) */
    uint16_t clip_count;   /* +0x06: 1..16 (9 in r126) */
    uint32_t sample_rate;  /* +0x08: 16000 */
    uint32_t total_bytes;  /* +0x0C: exact file size */
    uint32_t crc32;        /* +0x10: IEEE CRC32 over full file with crc32=0 */
    uint32_t reserved[3];  /* +0x14..+0x1F: 0 */
} Z8VoiceBinHeader;

_Static_assert(sizeof(Z8VoiceBinHeader) == 32u, "Z8VoiceBinHeader must be 32 B");

typedef struct z8_voice_clip_desc {
    uint32_t clip_id;      /* +0x00: Z8_VOICE_CLIP_* */
    uint32_t data_offset;  /* +0x04: byte offset from start of VOICE.BIN */
    uint32_t byte_len;     /* +0x08: IMA-ADPCM nibble payload byte count */
    uint32_t sample_count; /* +0x0C: exact 16 kHz mono output sample count */
    int16_t  init_pred;    /* +0x10: initial predictor (sample 0) */
    uint8_t  init_index;   /* +0x12: initial step index (0..88) */
    uint8_t  flags;        /* +0x13: reserved (0) */
    uint32_t reserved;     /* +0x14: 0 */
} Z8VoiceClipDesc;

_Static_assert(sizeof(Z8VoiceClipDesc) == 24u, "Z8VoiceClipDesc must be 24 B");

/* Exact 56-byte AudioApplicationService message envelope (matching PbRuntime.audio_msg) */
typedef struct z8_audio_app_msg {
    uint64_t link[3];      /* +0x00..+0x17: zeroed */
    uint64_t callback;     /* +0x18: void (*)(uint32_t event, void *context) */
    uint32_t id;           /* +0x20: Z8_AUDIO_MSG_* */
    uint32_t pad;          /* +0x24: 0 */
    void    *payload;      /* +0x28: pointer to 32-byte aligned payload */
    uint64_t ctx;          /* +0x30: callback context pointer */
} Z8AudioAppMsg;

_Static_assert(sizeof(Z8AudioAppMsg) == 56u, "Z8AudioAppMsg must be 56 B");

/* ============================================================================
 * 2. Injectable Host / Hardware Operations Table & Caller-Owned Context
 * ============================================================================ */

struct z8_voice_ctx;

typedef struct z8_voice_host_ops {
    void     *user;
    uint64_t (*now_us)(void *user);
    uint32_t (*audio_service_state)(void *user);
    uint32_t (*audio_driver_state)(void *user);
    int      (*audio_ring_info)(void *user, uint8_t **out_ring, uint32_t *out_capacity);
    void     (*post_audio_msg)(void *user, Z8AudioAppMsg *msg);
    uint32_t (*read_volume)(void *user);
    void     (*read_route)(void *user, uint8_t *out_speaker, uint8_t *out_headphone, uint8_t *out_hdmi);
    int      (*is_camera_muted)(void *user);
    void     (*beep_play)(void *user, uint32_t tone);
    void     (*flush_dcache)(void *user, const void *addr, uint32_t bytes);
    void     (*livephoto_suspend)(void *user, int suspend);
    int      (*livephoto_is_active)(void *user);
    void     (*publish_active_ctx)(void *user, struct z8_voice_ctx *ctx);
} Z8VoiceHostOps;

typedef struct z8_voice_ctx {
    uint32_t       magic;                    /* Z8_VOICE_CTX_MAGIC ('Z8VC') */
    uint32_t       mode;                     /* Z8_VOICE_MODE_* */
    uint32_t       gain_q8;                  /* Software PCM gain Q8 (256 = 1.0x default) */
    uint32_t       stage;                    /* Z8_VOICE_ST_* */

    /* Attached VOICE.BIN pack (caller owns backing memory; read-only!) */
    const uint8_t *pack_data;
    uint32_t       pack_bytes;
    uint32_t       pack_valid;
    uint32_t       pack_clip_count;

    /* AudioApplicationService async IPC buffers (must remain valid while in-flight!) */
    Z8AudioAppMsg  msg;
    _Alignas(8) uint8_t payload[32];
    uint32_t       ack_event;                /* Atomic reply latch (0 = pending) */
    uint32_t       stop_req;
    uint32_t       stop_retries;
    uint32_t       playing_bytes;
    uint64_t       stage_t0_us;

    /* Clip scheduling & preemption queue */
    uint8_t        active_clip;
    uint8_t        queued_clip;
    uint8_t        enroll_active;
    uint8_t        livephoto_suspended;
    uint8_t        pending_restore_livephoto;
    uint8_t        beep_pending_count;
    uint8_t        _pad0[2];
    uint64_t       beep_next_us;

    /* Telemetry counters */
    uint32_t       voice_plays;
    uint32_t       beep_fallbacks;
    uint32_t       muted_skips;
    uint32_t       errors;
    uint32_t       livephoto_suspends;
    uint32_t       livephoto_restores;

    /* Host / hardware ops */
    Z8VoiceHostOps ops;
} Z8VoiceCtx;

/* ============================================================================
 * 3. Public Pure-Integer APIs (0 .data/.bss, 0 FP, 0 SIMD)
 * ============================================================================ */

/* Standard IEEE 802.3 CRC32 (pure integer, zero external deps) */
uint32_t z8_voice_crc32_ieee(const uint8_t *data, uint32_t len);

/* Validate VOICE.BIN header, clip table bounds, and full-file IEEE CRC32.
 * Returns 1 if valid, 0 if corrupt/truncated/tampered. */
int z8_voice_pack_validate(const uint8_t *blob, uint32_t blob_bytes, uint32_t *out_clip_count);

/* Look up clip descriptor by clip_id inside a validated VOICE.BIN blob.
 * Returns 1 if found, 0 otherwise. */
int z8_voice_pack_find_clip(const uint8_t *blob, uint32_t blob_bytes,
                            uint32_t clip_id, Z8VoiceClipDesc *out_desc);

/* Pure-integer 4-bit IMA-ADPCM decode (16 kHz mono) + 3x linear upsample (48 kHz stereo s16)
 * with software Q8 volume scaling and clean zero-padded tail to ring_bytes!
 * Writes output stereo PCM bytes into ring_out[0..ring_bytes-1].
 * Returns number of active PCM bytes written (<= max_play_bytes), or 0 on error. */
uint32_t z8_voice_decode_to_ring(const uint8_t *blob, uint32_t blob_bytes,
                                 const Z8VoiceClipDesc *desc,
                                 uint32_t gain_q8,
                                 uint8_t *ring_out,
                                 uint32_t ring_bytes,
                                 uint32_t max_play_bytes);

/* Pure-integer built-in multi-tone PCM chime synthesizer (48 kHz stereo s16 -> PB_AUDIO_RING).
 * Works even when VOICE.BIN is absent AND even when Nikon's AF Beep menu is OFF!
 * Produces unmistakable distinct melodic cues for each clip_id (0..8). */
uint32_t z8_voice_synth_tone_to_ring(uint32_t clip_id,
                                     uint32_t gain_q8,
                                     uint8_t *ring_out,
                                     uint32_t ring_bytes,
                                     uint32_t max_play_bytes);

/* Lifecycle & configuration */
void z8_voice_init(Z8VoiceCtx *ctx, const Z8VoiceHostOps *ops);
void z8_voice_shutdown(Z8VoiceCtx *ctx);
void z8_voice_set_mode(Z8VoiceCtx *ctx, uint32_t mode);
void z8_voice_set_gain_q8(Z8VoiceCtx *ctx, uint32_t gain_q8);
int  z8_voice_attach_pack(Z8VoiceCtx *ctx, const uint8_t *blob, uint32_t blob_bytes);
void z8_voice_detach_pack(Z8VoiceCtx *ctx);

/* Enrollment session lifecycle (manages LivePhoto PB_AUDIO_DRIVER == 5 conflict guard!) */
void z8_voice_on_enroll_enter(Z8VoiceCtx *ctx);
void z8_voice_on_enroll_exit(Z8VoiceCtx *ctx);

/* Request playback of a clip ID (0..8). Preempts any lower/older in-flight clip cleanly.
 * Automatically respects camera mute, voice mode, and AudioBeepPlay fallback. */
int  z8_voice_play_clip(Z8VoiceCtx *ctx, uint32_t clip_id);

/* Request immediate stop of any active/queued clip. */
void z8_voice_stop(Z8VoiceCtx *ctx);

/* Non-blocking state machine poll (call from CPU2 worker loop ~5-20 ms). */
void z8_voice_tick(Z8VoiceCtx *ctx);

/* AudioApplicationService async callback entry (ignores 0x4318001B block progress). */
void z8_voice_on_audio_callback(Z8VoiceCtx *ctx, uint32_t event);

/* Native Nikon Z8 C3.11 hardware ops constructor (bare-metal ARM64 only). */
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_VOICE_HOST_TEST)
void z8_voice_get_native_ops(Z8VoiceHostOps *out_ops);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_VOICE_PROMPT_H */
