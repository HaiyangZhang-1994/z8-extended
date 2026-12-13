/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1)
 * Voice-Guided On-Camera Face Enrollment Prompt Engine (VOICE.BIN + AudioApplicationService).
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align -Oz):
 *   - 0 writable .data / .bss globals in ROM.
 *   - 0 FP instructions, 0 SIMD / Q-spills, 0 ARMv8.2+ instructions.
 *   - Pure integer 4-bit IMA-ADPCM decode + 3x linear 16 kHz mono -> 48 kHz stereo PCM.
 */
#include "z8_voice_prompt.h"
#include <string.h>

/* ============================================================================
 * 1. Read-Only Tables (.rodata only — ZERO writable globals!)
 * ============================================================================ */

static const int8_t k_ima_index_table[8] = {
    -1, -1, -1, -1, 2, 4, 6, 8
};

static const int16_t k_ima_step_table[89] = {
        7,     8,     9,    10,    11,    12,    13,    14,    16,    17,
       19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
       50,    55,    60,    66,    73,    80,    88,    97,   107,   118,
      130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
      337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
      876,   963,  1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
     2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
     5894,  6484,  7132,  7845,  8630,  9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

/* Compact 16-entry nibble CRC32 table (IEEE 802.3 polynomial 0xEDB88320, 64 B .rodata) */
static const uint32_t k_crc32_nib[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
};

/* Pure-integer 64-entry quarter-wave sine LUT in Q14 (0..16384, 128 B .rodata, 0 FP!) */
static const int16_t k_sin_q14[65] = {
        0,   402,   804,  1205,  1606,  2006,  2404,  2801,
     3196,  3590,  3981,  4370,  4756,  5139,  5520,  5897,
     6270,  6639,  7005,  7366,  7723,  8076,  8423,  8765,
     9102,  9434,  9760, 10080, 10394, 10702, 11003, 11297,
    11585, 11866, 12140, 12406, 12665, 12916, 13160, 13395,
    13623, 13842, 14053, 14256, 14449, 14635, 14811, 14978,
    15137, 15286, 15426, 15557, 15679, 15791, 15893, 15986,
    16069, 16143, 16207, 16261, 16305, 16340, 16364, 16379,
    16384
};

/* ============================================================================
 * 2. Strict-Alignment Little-Endian Helpers & IEEE CRC32
 * ============================================================================ */

static inline uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8u));
}

static inline uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static inline void wr_s16_stereo_le(uint8_t *dst, int16_t sample) {
    uint16_t u = (uint16_t)sample;
    uint8_t lo = (uint8_t)(u & 0xFFu);
    uint8_t hi = (uint8_t)((u >> 8u) & 0xFFu);
    dst[0] = lo;
    dst[1] = hi;
    dst[2] = lo;
    dst[3] = hi;
}

static inline int16_t clamp_s16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static uint32_t crc32_update_bytes(uint32_t crc, const uint8_t *data, uint32_t len) {
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        crc = (crc >> 4u) ^ k_crc32_nib[crc & 0x0Fu];
        crc = (crc >> 4u) ^ k_crc32_nib[crc & 0x0Fu];
    }
    return crc;
}

uint32_t z8_voice_crc32_ieee(const uint8_t *data, uint32_t len) {
    if (!data && len > 0u) return 0u;
    uint32_t crc = 0xFFFFFFFFu;
    crc = crc32_update_bytes(crc, data, len);
    return crc ^ 0xFFFFFFFFu;
}

/* ============================================================================
 * 3. VOICE.BIN Validation, Lookup & Pure-Integer IMA-ADPCM + 3x Upsampler
 * ============================================================================ */

static void parse_header(const uint8_t *blob, Z8VoiceBinHeader *h) {
    h->magic       = rd_u32_le(blob + 0x00u);
    h->version     = rd_u16_le(blob + 0x04u);
    h->clip_count  = rd_u16_le(blob + 0x06u);
    h->sample_rate = rd_u32_le(blob + 0x08u);
    h->total_bytes = rd_u32_le(blob + 0x0Cu);
    h->crc32       = rd_u32_le(blob + 0x10u);
    h->reserved[0] = rd_u32_le(blob + 0x14u);
    h->reserved[1] = rd_u32_le(blob + 0x18u);
    h->reserved[2] = rd_u32_le(blob + 0x1Cu);
}

static void parse_clip_desc(const uint8_t *p, Z8VoiceClipDesc *d) {
    d->clip_id      = rd_u32_le(p + 0x00u);
    d->data_offset  = rd_u32_le(p + 0x04u);
    d->byte_len     = rd_u32_le(p + 0x08u);
    d->sample_count = rd_u32_le(p + 0x0Cu);
    d->init_pred    = (int16_t)rd_u16_le(p + 0x10u);
    d->init_index   = p[0x12u];
    d->flags        = p[0x13u];
    d->reserved     = rd_u32_le(p + 0x14u);
}

int z8_voice_pack_validate(const uint8_t *blob, uint32_t blob_bytes, uint32_t *out_clip_count) {
    if (out_clip_count) *out_clip_count = 0u;
    if (!blob || blob_bytes < sizeof(Z8VoiceBinHeader)) return 0;

    Z8VoiceBinHeader h;
    parse_header(blob, &h);
    if (h.magic != Z8_VOICE_BIN_MAGIC ||
        h.version != Z8_VOICE_BIN_VERSION ||
        h.sample_rate != Z8_VOICE_SAMPLE_RATE_IN ||
        h.clip_count == 0u || h.clip_count > Z8_VOICE_MAX_CLIPS ||
        h.total_bytes != blob_bytes) {
        return 0;
    }

    uint32_t table_end = (uint32_t)sizeof(Z8VoiceBinHeader) +
                         (uint32_t)h.clip_count * (uint32_t)sizeof(Z8VoiceClipDesc);
    if (table_end > blob_bytes) return 0;

    /* Full-file IEEE CRC32 with header crc32 field (+0x10..+0x13) zeroed (zero heap/stack copy!) */
    static const uint8_t k_zero4[4] = { 0u, 0u, 0u, 0u };
    uint32_t crc = 0xFFFFFFFFu;
    crc = crc32_update_bytes(crc, blob, 0x10u);
    crc = crc32_update_bytes(crc, k_zero4, 4u);
    crc = crc32_update_bytes(crc, blob + 0x14u, blob_bytes - 0x14u);
    crc ^= 0xFFFFFFFFu;
    if (crc != h.crc32) return 0;

    /* Validate every clip descriptor bounds & ADPCM parameters */
    for (uint32_t i = 0u; i < (uint32_t)h.clip_count; ++i) {
        Z8VoiceClipDesc d;
        parse_clip_desc(blob + sizeof(Z8VoiceBinHeader) + i * sizeof(Z8VoiceClipDesc), &d);
        if (d.init_index > 88u) return 0;
        if (d.sample_count == 0u || d.sample_count > Z8_PB_AUDIO_MAX_IN_SAMPLES) return 0;
        uint32_t need_bytes = (d.sample_count > 1u) ? (d.sample_count / 2u) : 0u;
        if (d.byte_len < need_bytes) return 0;
        if (d.data_offset < table_end || d.data_offset > blob_bytes) return 0;
        if (d.byte_len > blob_bytes - d.data_offset) return 0;
    }

    if (out_clip_count) *out_clip_count = (uint32_t)h.clip_count;
    return 1;
}

int z8_voice_pack_find_clip(const uint8_t *blob, uint32_t blob_bytes,
                            uint32_t clip_id, Z8VoiceClipDesc *out_desc) {
    if (!blob || !out_desc || blob_bytes < sizeof(Z8VoiceBinHeader)) return 0;
    Z8VoiceBinHeader h;
    parse_header(blob, &h);
    if (h.magic != Z8_VOICE_BIN_MAGIC || h.version != Z8_VOICE_BIN_VERSION ||
        h.clip_count == 0u || h.clip_count > Z8_VOICE_MAX_CLIPS) {
        return 0;
    }
    uint32_t table_end = (uint32_t)sizeof(Z8VoiceBinHeader) +
                         (uint32_t)h.clip_count * (uint32_t)sizeof(Z8VoiceClipDesc);
    if (table_end > blob_bytes) return 0;

    for (uint32_t i = 0u; i < (uint32_t)h.clip_count; ++i) {
        Z8VoiceClipDesc d;
        parse_clip_desc(blob + sizeof(Z8VoiceBinHeader) + i * sizeof(Z8VoiceClipDesc), &d);
        if (d.clip_id == clip_id) {
            if (d.init_index > 88u || d.data_offset < table_end ||
                d.data_offset > blob_bytes || d.byte_len > blob_bytes - d.data_offset) {
                return 0;
            }
            *out_desc = d;
            return 1;
        }
    }
    return 0;
}

static inline int16_t scale_sample_q8(int32_t s, uint32_t gain_q8) {
    if (gain_q8 == 256u) return clamp_s16(s);
    int32_t scaled = (s * (int32_t)gain_q8) >> 8;
    return clamp_s16(scaled);
}

uint32_t z8_voice_decode_to_ring(const uint8_t *blob, uint32_t blob_bytes,
                                 const Z8VoiceClipDesc *desc,
                                 uint32_t gain_q8,
                                 uint8_t *ring_out,
                                 uint32_t ring_bytes,
                                 uint32_t max_play_bytes) {
    if (!blob || !desc || !ring_out || ring_bytes < 12u || max_play_bytes < 12u) return 0u;
    if (max_play_bytes > ring_bytes) max_play_bytes = ring_bytes;
    if (desc->sample_count == 0u || desc->init_index > 88u) return 0u;
    if (desc->data_offset > blob_bytes || desc->byte_len > blob_bytes - desc->data_offset) return 0u;

    uint32_t max_in = max_play_bytes / 12u; /* 1 input @ 16 kHz -> 3 frames @ 48 kHz * 4 B = 12 B */
    uint32_t n_in = desc->sample_count;
    if (n_in > max_in) n_in = max_in;
    if (n_in == 0u) return 0u;

    uint32_t need_nib_bytes = (n_in > 1u) ? (n_in / 2u) : 0u;
    if (desc->byte_len < need_nib_bytes) return 0u;

    const uint8_t *adpcm = blob + desc->data_offset;
    int32_t pred = (int32_t)desc->init_pred;
    int32_t idx  = (int32_t)desc->init_index;
    int32_t prev = pred;

    uint8_t *dst = ring_out;
    uint32_t written = 0u;

    for (uint32_t i = 0u; i + 1u < n_in; ++i) {
        uint8_t b   = adpcm[i >> 1u];
        uint32_t nib = ((i & 1u) == 0u) ? (uint32_t)(b & 0x0Fu) : (uint32_t)((b >> 4u) & 0x0Fu);
        int32_t step = (int32_t)k_ima_step_table[idx];
        int32_t diff = step >> 3;
        if (nib & 1u) diff += step >> 2;
        if (nib & 2u) diff += step >> 1;
        if (nib & 4u) diff += step;
        if (nib & 8u) pred -= diff;
        else          pred += diff;
        if (pred > 32767) pred = 32767;
        else if (pred < -32768) pred = -32768;

        idx += (int32_t)k_ima_index_table[nib & 7u];
        if (idx < 0) idx = 0;
        else if (idx > 88) idx = 88;

        /* Pure-integer 3x linear interpolation: prev -> pred */
        int32_t y0 = prev;
        int32_t y1 = (2 * prev + pred) / 3;
        int32_t y2 = (prev + 2 * pred) / 3;

        wr_s16_stereo_le(dst + 0u, scale_sample_q8(y0, gain_q8));
        wr_s16_stereo_le(dst + 4u, scale_sample_q8(y1, gain_q8));
        wr_s16_stereo_le(dst + 8u, scale_sample_q8(y2, gain_q8));
        dst     += 12u;
        written += 12u;
        prev     = pred;
    }

    /* Emit final input sample across 3 frames cleanly */
    {
        int16_t tail_s = scale_sample_q8(prev, gain_q8);
        wr_s16_stereo_le(dst + 0u, tail_s);
        wr_s16_stereo_le(dst + 4u, tail_s);
        wr_s16_stereo_le(dst + 8u, tail_s);
        written += 12u;
    }

    /* Clean zero-padded tail to end of ring so serial DMA never wraps onto stale audio */
    if (written < ring_bytes) {
        memset(ring_out + written, 0, ring_bytes - written);
    }
    return written;
}

/* Pure-integer sine evaluation: phase in [0..65535] -> [-16384..+16384] */
static int32_t vp_sin_q14(uint32_t phase16) {
    uint32_t q = (phase16 >> 14u) & 3u;
    uint32_t idx = (phase16 >> 8u) & 63u;
    int32_t v;
    if (q == 0u)      v =  (int32_t)k_sin_q14[idx];
    else if (q == 1u) v =  (int32_t)k_sin_q14[64u - idx];
    else if (q == 2u) v = -(int32_t)k_sin_q14[idx];
    else              v = -(int32_t)k_sin_q14[64u - idx];
    return v;
}

typedef struct {
    uint16_t freq_hz;    /* 0 = silence gap */
    uint8_t  dur_ms;     /* note duration in ms (1..255) */
    uint8_t  add_harm;   /* 1 = add gentle 2nd/3rd harmonic (warning buzz) */
} VpToneNote;

typedef struct {
    uint8_t off;
    uint8_t cnt;
} VpTonePat;

_Static_assert(sizeof(VpToneNote) == 4u, "VpToneNote must be compact 4 B");

/* Pure-integer built-in PCM chime synthesizer (48 kHz stereo s16 into PB_AUDIO_RING).
 * Unmistakable audio cues even without VOICE.BIN and even when Nikon AF Beep is OFF! */
uint32_t z8_voice_synth_tone_to_ring(uint32_t clip_id,
                                     uint32_t gain_q8,
                                     uint8_t *ring_out,
                                     uint32_t ring_bytes,
                                     uint32_t max_play_bytes) {
    if (!ring_out || ring_bytes < 1920u || max_play_bytes < 1920u) return 0u;
    if (max_play_bytes > ring_bytes) max_play_bytes = ring_bytes;

    /* r126 9 distinct melodic patterns (compact flat .rodata descriptor table, 0 FP/SIMD):
     *   0 FRONT        : 1x clean mid ping (880 Hz)
     *   1 STEP1_OK     : 2x rising chime (784 -> 1047 Hz)
     *   2 STEP2_OK     : 2x bright high rising chime (988 -> 1319 Hz)
     *   3 DONE         : 3x A-major triad (880 -> 1109 -> 1319 Hz)
     *   4 SWITCH_AF    : 3x neutral toggle (698 -> 523 -> 698 Hz)
     *   5 DUP_FACE     : 2x flat mid-low (587 Hz x 2)
     *   6 OCCLUDED     : 2x low descending warn (440 -> 294 Hz, harmonic)
     *   7 WRONG_PERSON : 3x low descending alert (494 -> 392 -> 262 Hz, harmonic)
     *   8 ADD_SIDE     : 2x gentle rising nudge (659 -> 880 Hz) */
    static const VpToneNote k_notes[32] = {
        /* 0 FRONT (off=0, cnt=2) */
        {  880u, 150u, 0u }, { 0u, 40u, 0u },
        /* 1 STEP1_OK (off=2, cnt=3) */
        {  784u, 110u, 0u }, { 0u, 35u, 0u }, { 1047u, 150u, 0u },
        /* 2 STEP2_OK (off=5, cnt=3) */
        {  988u, 110u, 0u }, { 0u, 35u, 0u }, { 1319u, 160u, 0u },
        /* 3 DONE (off=8, cnt=5) */
        {  880u,  95u, 0u }, { 0u, 25u, 0u }, { 1109u,  95u, 0u }, { 0u, 25u, 0u }, { 1319u, 210u, 0u },
        /* 4 SWITCH_AF (off=13, cnt=5) */
        {  698u,  80u, 0u }, { 0u, 35u, 0u }, {  523u,  80u, 0u }, { 0u, 35u, 0u }, {  698u, 110u, 0u },
        /* 5 DUP_FACE (off=18, cnt=3) */
        {  587u, 110u, 0u }, { 0u, 60u, 0u }, {  587u, 130u, 0u },
        /* 6 OCCLUDED (off=21, cnt=3) */
        {  440u, 135u, 1u }, { 0u, 45u, 0u }, {  294u, 190u, 1u },
        /* 7 WRONG_PERSON (off=24, cnt=5) */
        {  494u,  90u, 1u }, { 0u, 35u, 0u }, {  392u,  90u, 1u }, { 0u, 35u, 0u }, {  262u, 155u, 1u },
        /* 8 ADD_SIDE (off=29, cnt=3) */
        {  659u,  95u, 0u }, { 0u, 35u, 0u }, {  880u, 130u, 0u },
    };
    static const VpTonePat k_pat[Z8_VOICE_CLIP_COUNT] = {
        {  0u, 2u }, /* 0 FRONT        */
        {  2u, 3u }, /* 1 STEP1_OK     */
        {  5u, 3u }, /* 2 STEP2_OK     */
        {  8u, 5u }, /* 3 DONE         */
        { 13u, 5u }, /* 4 SWITCH_AF    */
        { 18u, 3u }, /* 5 DUP_FACE     */
        { 21u, 3u }, /* 6 OCCLUDED     */
        { 24u, 5u }, /* 7 WRONG_PERSON */
        { 29u, 3u }, /* 8 ADD_SIDE     */
    };

    uint32_t pid = (clip_id < Z8_VOICE_CLIP_COUNT) ? clip_id : 0u;
    const VpToneNote *notes = &k_notes[k_pat[pid].off];
    uint32_t n_notes = (uint32_t)k_pat[pid].cnt;

    uint32_t written = 0u;
    for (uint32_t k = 0u; k < n_notes && written < max_play_bytes; ++k) {
        uint32_t frames = (uint32_t)notes[k].dur_ms * 48u; /* 48 frames per ms @ 48 kHz */
        uint32_t max_fr = (max_play_bytes - written) >> 2u;
        if (frames > max_fr) frames = max_fr;
        uint32_t freq = (uint32_t)notes[k].freq_hz;
        /* phase_inc in 16.16 fixed point: (freq * 65536) / 48000 per frame */
        uint32_t phase_inc = (uint32_t)(((uint64_t)freq * UINT64_C(65536) * UINT64_C(256)) / UINT64_C(48000));
        uint32_t phase24 = 0u;
        uint32_t ramp = (frames > 768u) ? 384u : (frames >> 1u); /* 8 ms smooth attack/release */

        for (uint32_t f = 0u; f < frames; ++f) {
            int32_t s = 0;
            if (freq != 0u) {
                uint32_t ph16 = (phase24 >> 8u) & 0xFFFFu;
                int32_t v = vp_sin_q14(ph16);
                if (notes[k].add_harm) {
                    /* Gentle 2nd + 3rd harmonic makes alert/occlusion buzz unmistakably distinct */
                    v = (v * 3 + vp_sin_q14((ph16 * 2u) & 0xFFFFu) +
                         (vp_sin_q14((ph16 * 3u) & 0xFFFFu) >> 1)) >> 2;
                }
                /* Smooth linear attack/release envelope (0 clicks!) */
                uint32_t env = 256u;
                if (ramp > 0u) {
                    if (f < ramp) env = (f * 256u) / ramp;
                    else if (frames - 1u - f < ramp) env = ((frames - 1u - f) * 256u) / ramp;
                }
                /* Target ~55% full-scale peak (18000) for crisp speaker audibility without clipping */
                s = (int32_t)(((int64_t)v * 18000LL * (int64_t)env) >> 22);
                phase24 += phase_inc;
            }
            wr_s16_stereo_le(ring_out + written, scale_sample_q8(s, gain_q8));
            written += 4u;
        }
    }

    if (written < ring_bytes) {
        memset(ring_out + written, 0, ring_bytes - written);
    }
    return written;
}

/* ============================================================================
 * 4. Async AudioApplicationService Callback & Internal Helpers
 * ============================================================================ */

static inline uint64_t vp_now_us(const Z8VoiceCtx *ctx) {
    return (ctx->ops.now_us) ? ctx->ops.now_us(ctx->ops.user) : 0u;
}

static inline int vp_is_muted(const Z8VoiceCtx *ctx) {
    if (ctx->ops.is_camera_muted) {
        return ctx->ops.is_camera_muted(ctx->ops.user) ? 1 : 0;
    }
    return 0;
}

static inline void vp_livephoto_restore_now(Z8VoiceCtx *ctx) {
    if (ctx->livephoto_suspended) {
        if (ctx->ops.livephoto_suspend) {
            ctx->ops.livephoto_suspend(ctx->ops.user, 0);
        }
        ctx->livephoto_suspended = 0u;
        ctx->livephoto_restores++;
    }
    ctx->pending_restore_livephoto = 0u;
}

static void vp_trigger_beep_fallback(Z8VoiceCtx *ctx, uint32_t clip_id, int count_as_fallback) {
    if (vp_is_muted(ctx)) {
        ctx->muted_skips++;
        return;
    }
    if (!ctx->ops.beep_play) return;
    if (count_as_fallback) ctx->beep_fallbacks++;

    /* 1 beep for guidance/step captured, 2 beeps (140 ms apart) for enrollment DONE */
    ctx->ops.beep_play(ctx->ops.user, 1u);
    if (clip_id == Z8_VOICE_CLIP_DONE) {
        ctx->beep_pending_count = 1u;
        ctx->beep_next_us = vp_now_us(ctx) + Z8_VOICE_DOUBLE_BEEP_US;
    } else {
        ctx->beep_pending_count = 0u;
        ctx->beep_next_us = 0u;
    }
}

void z8_voice_on_audio_callback(Z8VoiceCtx *ctx, uint32_t event) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    /* 0x4318001B = block-played notification: ignore so it never clobbers command acks */
    if (event != Z8_AUDIO_MSG_BLOCK_DONE) {
        __atomic_store_n(&ctx->ack_event, event, __ATOMIC_RELEASE);
    }
}

static void vp_audio_cb_trampoline(uint32_t event, void *context) {
    Z8VoiceCtx *ctx = (Z8VoiceCtx *)0;
    if (context) {
        Z8VoiceCtx *cand = (Z8VoiceCtx *)context;
        if (cand->magic == Z8_VOICE_CTX_MAGIC) {
            ctx = cand;
        }
    }
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_VOICE_HOST_TEST)
    if (!ctx) {
        uintptr_t p = __atomic_load_n((volatile uintptr_t *)(uintptr_t)Z8_VOICE_ACTIVE_CTX_VA,
                                      __ATOMIC_ACQUIRE);
        if (p >= UINT64_C(0x0A00000000) && p <= UINT64_C(0x0A40000000) - sizeof(Z8VoiceCtx) &&
            (p & 7u) == 0u) {
            Z8VoiceCtx *cand = (Z8VoiceCtx *)p;
            if (cand->magic == Z8_VOICE_CTX_MAGIC) {
                ctx = cand;
            }
        }
    }
#endif
    if (ctx) {
        z8_voice_on_audio_callback(ctx, event);
    }
}

static void vp_post_msg(Z8VoiceCtx *ctx, uint32_t msg_id) {
    memset(&ctx->msg, 0, sizeof(ctx->msg));
    ctx->msg.callback = (uint64_t)(uintptr_t)vp_audio_cb_trampoline;
    ctx->msg.id       = msg_id;
    ctx->msg.payload  = ctx->payload;
    ctx->msg.ctx      = (uint64_t)(uintptr_t)ctx;
    __atomic_store_n(&ctx->ack_event, 0u, __ATOMIC_RELEASE);
    ctx->stage_t0_us = vp_now_us(ctx);
    if (ctx->ops.post_audio_msg) {
        ctx->ops.post_audio_msg(ctx->ops.user, &ctx->msg);
    }
}

static void vp_begin_stop(Z8VoiceCtx *ctx) {
    memset(ctx->payload, 0, sizeof(ctx->payload));
    ctx->stop_retries = 0u;
    ctx->stage        = Z8_VOICE_ST_STOPPING;
    vp_post_msg(ctx, Z8_AUDIO_MSG_STOP);
}

static int vp_try_start_clip(Z8VoiceCtx *ctx, uint32_t clip_id) {
    if (vp_is_muted(ctx)) {
        ctx->muted_skips++;
        return 0;
    }
    if (ctx->mode == Z8_VOICE_MODE_OFF) {
        return 0;
    }
    if (ctx->stage == Z8_VOICE_ST_FAULT) {
        vp_trigger_beep_fallback(ctx, clip_id, 1);
        return 1;
    }

    /* Decide PCM source:
     *   - Z8_VOICE_MODE_VOICE: use VOICE.BIN clip if valid & present, else built-in PCM tone!
     *   - Z8_VOICE_MODE_BEEP_ONLY: always use built-in distinct PCM tones via PB_AUDIO_RING
     *     (audible even if Nikon AF Beep menu is OFF; falls back to AudioBeepPlay only if ring unavailable!). */
    Z8VoiceClipDesc desc;
    int use_voice_bin = (ctx->mode == Z8_VOICE_MODE_VOICE &&
                         ctx->pack_valid && ctx->pack_data &&
                         z8_voice_pack_find_clip(ctx->pack_data, ctx->pack_bytes, clip_id, &desc)) ? 1 : 0;

    uint32_t svc = ctx->ops.audio_service_state ? ctx->ops.audio_service_state(ctx->ops.user) : 0u;
    uint32_t drv = ctx->ops.audio_driver_state  ? ctx->ops.audio_driver_state(ctx->ops.user)  : 1u;
    if (svc != 0u || drv != 1u) {
        /* If LivePhoto owns audio driver (drv == 5), request suspend and wait cleanly */
        if (drv == 5u && !ctx->livephoto_suspended && ctx->ops.livephoto_suspend) {
            ctx->ops.livephoto_suspend(ctx->ops.user, 1);
            ctx->livephoto_suspended = 1u;
            ctx->livephoto_suspends++;
        }
        ctx->active_clip = (uint8_t)clip_id;
        ctx->stop_req    = 0u;
        if (ctx->stage != Z8_VOICE_ST_WAIT_DRIVER) {
            ctx->stage       = Z8_VOICE_ST_WAIT_DRIVER;
            ctx->stage_t0_us = vp_now_us(ctx);
        }
        return 1;
    }

    uint8_t *ring = (uint8_t *)0;
    uint32_t cap  = 0u;
    if (!ctx->ops.audio_ring_info ||
        !ctx->ops.audio_ring_info(ctx->ops.user, &ring, &cap) ||
        !ring || cap < Z8_PB_AUDIO_RING_BYTES) {
        vp_trigger_beep_fallback(ctx, clip_id, (ctx->mode == Z8_VOICE_MODE_VOICE) ? 1 : 0);
        ctx->stage = Z8_VOICE_ST_IDLE;
        return 1;
    }

    /* Decode VOICE.BIN ADPCM or synthesize built-in distinct melodic PCM cue into PB_AUDIO_RING */
    uint32_t pcm_bytes = 0u;
    if (use_voice_bin) {
        pcm_bytes = z8_voice_decode_to_ring(
            ctx->pack_data, ctx->pack_bytes, &desc,
            ctx->gain_q8, ring, Z8_PB_AUDIO_RING_BYTES, Z8_PB_AUDIO_PLAY_BYTES
        );
    } else {
        pcm_bytes = z8_voice_synth_tone_to_ring(
            clip_id, ctx->gain_q8, ring, Z8_PB_AUDIO_RING_BYTES, Z8_PB_AUDIO_PLAY_BYTES
        );
        if (ctx->mode == Z8_VOICE_MODE_VOICE) {
            ctx->beep_fallbacks++;
        }
    }
    if (pcm_bytes == 0u) {
        vp_trigger_beep_fallback(ctx, clip_id, 1);
        ctx->stage = Z8_VOICE_ST_IDLE;
        return 1;
    }

    if (ctx->ops.flush_dcache) {
        ctx->ops.flush_dcache(ctx->ops.user, ring, Z8_PB_AUDIO_RING_BYTES);
    }
    if (ctx->ops.publish_active_ctx) {
        ctx->ops.publish_active_ctx(ctx->ops.user, ctx);
    }

    /* Stage 1: 0x43180014 Open (48 kHz 16-bit stereo format code = 5, mode = 1) */
    memset(ctx->payload, 0, sizeof(ctx->payload));
    ctx->payload[4]  = 5u;
    ctx->payload[12] = 1u;
    ctx->active_clip   = (uint8_t)clip_id;
    ctx->playing_bytes = pcm_bytes;
    ctx->stop_req      = 0u;
    ctx->stage         = Z8_VOICE_ST_OPENING;
    vp_post_msg(ctx, Z8_AUDIO_MSG_OPEN);
    return 1;
}

/* ============================================================================
 * 5. Public Lifecycle, Play/Stop & Non-Blocking State Machine Tick
 * ============================================================================ */

void z8_voice_init(Z8VoiceCtx *ctx, const Z8VoiceHostOps *ops) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->magic       = Z8_VOICE_CTX_MAGIC;
    ctx->mode        = Z8_VOICE_MODE_VOICE;
    ctx->gain_q8     = 256u;
    ctx->stage       = Z8_VOICE_ST_IDLE;
    ctx->active_clip = Z8_VOICE_CLIP_NONE;
    ctx->queued_clip = Z8_VOICE_CLIP_NONE;
    if (ops) {
        ctx->ops = *ops;
    }
    if (ctx->ops.publish_active_ctx) {
        ctx->ops.publish_active_ctx(ctx->ops.user, ctx);
    }
}

void z8_voice_shutdown(Z8VoiceCtx *ctx) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    z8_voice_on_enroll_exit(ctx);
    if (ctx->ops.publish_active_ctx) {
        ctx->ops.publish_active_ctx(ctx->ops.user, (Z8VoiceCtx *)0);
    }
    ctx->magic = 0u;
}

void z8_voice_set_mode(Z8VoiceCtx *ctx, uint32_t mode) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    if (mode >= Z8_VOICE_MODE_COUNT) mode = Z8_VOICE_MODE_VOICE;
    ctx->mode = mode;
    if (mode == Z8_VOICE_MODE_OFF) {
        z8_voice_stop(ctx);
    }
}

void z8_voice_set_gain_q8(Z8VoiceCtx *ctx, uint32_t gain_q8) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    if (gain_q8 > 512u) gain_q8 = 512u;
    ctx->gain_q8 = gain_q8;
}

int z8_voice_attach_pack(Z8VoiceCtx *ctx, const uint8_t *blob, uint32_t blob_bytes) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return 0;
    ctx->pack_data       = (const uint8_t *)0;
    ctx->pack_bytes      = 0u;
    ctx->pack_valid      = 0u;
    ctx->pack_clip_count = 0u;

    uint32_t cnt = 0u;
    if (!z8_voice_pack_validate(blob, blob_bytes, &cnt)) {
        return 0;
    }
    ctx->pack_data       = blob;
    ctx->pack_bytes      = blob_bytes;
    ctx->pack_valid      = 1u;
    ctx->pack_clip_count = cnt;
    return 1;
}

void z8_voice_detach_pack(Z8VoiceCtx *ctx) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    ctx->pack_data       = (const uint8_t *)0;
    ctx->pack_bytes      = 0u;
    ctx->pack_valid      = 0u;
    ctx->pack_clip_count = 0u;
}

void z8_voice_on_enroll_enter(Z8VoiceCtx *ctx) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    ctx->enroll_active             = 1u;
    ctx->pending_restore_livephoto = 0u;
    if (ctx->mode != Z8_VOICE_MODE_OFF && !ctx->livephoto_suspended) {
        int lp_act = (ctx->ops.livephoto_is_active && ctx->ops.livephoto_is_active(ctx->ops.user));
        uint32_t drv = ctx->ops.audio_driver_state ? ctx->ops.audio_driver_state(ctx->ops.user) : 1u;
        if ((lp_act || drv == 5u) && ctx->ops.livephoto_suspend) {
            ctx->ops.livephoto_suspend(ctx->ops.user, 1);
            ctx->livephoto_suspended = 1u;
            ctx->livephoto_suspends++;
        }
    }
}

void z8_voice_on_enroll_exit(Z8VoiceCtx *ctx) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    ctx->enroll_active      = 0u;
    ctx->queued_clip        = Z8_VOICE_CLIP_NONE;
    ctx->beep_pending_count = 0u;

    if (ctx->stage == Z8_VOICE_ST_IDLE || ctx->stage == Z8_VOICE_ST_WAIT_DRIVER ||
        ctx->stage == Z8_VOICE_ST_FAULT) {
        if (ctx->stage == Z8_VOICE_ST_WAIT_DRIVER) {
            ctx->stage = Z8_VOICE_ST_IDLE;
            ctx->active_clip = Z8_VOICE_CLIP_NONE;
        }
        vp_livephoto_restore_now(ctx);
    } else {
        ctx->stop_req = 1u;
        ctx->pending_restore_livephoto = 1u;
    }
}

int z8_voice_play_clip(Z8VoiceCtx *ctx, uint32_t clip_id) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC || clip_id >= Z8_VOICE_MAX_CLIPS) return 0;
    if (ctx->mode == Z8_VOICE_MODE_OFF) return 0;
    if (vp_is_muted(ctx)) {
        ctx->muted_skips++;
        return 0;
    }
    if (ctx->stage == Z8_VOICE_ST_FAULT) {
        vp_trigger_beep_fallback(ctx, clip_id, (ctx->mode == Z8_VOICE_MODE_VOICE) ? 1 : 0);
        return 1;
    }
    if (ctx->stage == Z8_VOICE_ST_IDLE) {
        return vp_try_start_clip(ctx, clip_id);
    }
    if (ctx->stage == Z8_VOICE_ST_WAIT_DRIVER) {
        /* Replace waiting clip with newest request */
        ctx->active_clip = (uint8_t)clip_id;
        return 1;
    }

    /* In-flight playback: queue newest clip and preempt current playback cleanly via Stop */
    ctx->queued_clip = (uint8_t)clip_id;
    ctx->stop_req    = 1u;
    return 1;
}

void z8_voice_stop(Z8VoiceCtx *ctx) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    ctx->queued_clip        = Z8_VOICE_CLIP_NONE;
    ctx->beep_pending_count = 0u;
    if (ctx->stage == Z8_VOICE_ST_WAIT_DRIVER) {
        ctx->stage       = Z8_VOICE_ST_IDLE;
        ctx->active_clip = Z8_VOICE_CLIP_NONE;
    } else if (ctx->stage >= Z8_VOICE_ST_OPENING && ctx->stage <= Z8_VOICE_ST_PLAYING) {
        ctx->stop_req = 1u;
    }
}

void z8_voice_tick(Z8VoiceCtx *ctx) {
    if (!ctx || ctx->magic != Z8_VOICE_CTX_MAGIC) return;
    uint64_t now = vp_now_us(ctx);

    /* Non-blocking double-beep scheduler */
    if (ctx->beep_pending_count > 0u && now >= ctx->beep_next_us) {
        ctx->beep_pending_count--;
        if (!vp_is_muted(ctx) && ctx->ops.beep_play) {
            ctx->ops.beep_play(ctx->ops.user, 1u);
        }
        if (ctx->beep_pending_count > 0u) {
            ctx->beep_next_us = now + Z8_VOICE_DOUBLE_BEEP_US;
        }
    }

    uint32_t st = ctx->stage;
    if (st == Z8_VOICE_ST_IDLE) {
        if (ctx->queued_clip != Z8_VOICE_CLIP_NONE) {
            uint32_t next_clip = (uint32_t)ctx->queued_clip;
            ctx->queued_clip = Z8_VOICE_CLIP_NONE;
            (void)vp_try_start_clip(ctx, next_clip);
            return;
        }
        if (ctx->pending_restore_livephoto) {
            vp_livephoto_restore_now(ctx);
        }
        return;
    }
    if (st == Z8_VOICE_ST_FAULT) {
        ctx->queued_clip = Z8_VOICE_CLIP_NONE;
        if (ctx->pending_restore_livephoto) {
            vp_livephoto_restore_now(ctx);
        }
        return;
    }

    /* Stage WAIT_DRIVER: waiting for LivePhoto to release PB_AUDIO_DRIVER == 5 -> 1 */
    if (st == Z8_VOICE_ST_WAIT_DRIVER) {
        if (ctx->stop_req) {
            ctx->stage       = Z8_VOICE_ST_IDLE;
            ctx->active_clip = Z8_VOICE_CLIP_NONE;
            ctx->stop_req    = 0u;
            if (ctx->pending_restore_livephoto) vp_livephoto_restore_now(ctx);
            return;
        }
        uint32_t svc = ctx->ops.audio_service_state ? ctx->ops.audio_service_state(ctx->ops.user) : 0u;
        uint32_t drv = ctx->ops.audio_driver_state  ? ctx->ops.audio_driver_state(ctx->ops.user)  : 1u;
        if (svc == 0u && drv == 1u) {
            uint32_t cid = ctx->active_clip;
            ctx->stage = Z8_VOICE_ST_IDLE;
            (void)vp_try_start_clip(ctx, cid);
            return;
        }
        if (now >= ctx->stage_t0_us && (now - ctx->stage_t0_us) >= Z8_VOICE_DRIVER_WAIT_US) {
            uint32_t cid = ctx->active_clip;
            ctx->stage       = Z8_VOICE_ST_IDLE;
            ctx->active_clip = Z8_VOICE_CLIP_NONE;
            vp_trigger_beep_fallback(ctx, cid, 1);
            if (ctx->pending_restore_livephoto) vp_livephoto_restore_now(ctx);
        }
        return;
    }

    /* Stage PLAYING: wait exact PCM duration or preempt early on stop_req */
    if (st == Z8_VOICE_ST_PLAYING) {
        uint64_t dur_us = ((uint64_t)ctx->playing_bytes * UINT64_C(1000) + UINT64_C(191)) / UINT64_C(192);
        if (!ctx->stop_req && now >= ctx->stage_t0_us && (now - ctx->stage_t0_us) < dur_us) {
            return;
        }
        vp_begin_stop(ctx);
        return;
    }

    /* Async command stages: wait for AudioApplicationService reply callback */
    uint32_t ack = __atomic_load_n(&ctx->ack_event, __ATOMIC_ACQUIRE);
    if (ack == 0u) {
        if (now >= ctx->stage_t0_us && (now - ctx->stage_t0_us) > Z8_VOICE_REPLY_TIMEOUT_US) {
            ctx->errors++;
            ctx->stage       = Z8_VOICE_ST_FAULT;
            ctx->queued_clip = Z8_VOICE_CLIP_NONE;
            uint32_t cid     = ctx->active_clip;
            ctx->active_clip = Z8_VOICE_CLIP_NONE;
            if (cid < Z8_VOICE_MAX_CLIPS && !ctx->stop_req) {
                vp_trigger_beep_fallback(ctx, cid, 1);
            }
            if (ctx->pending_restore_livephoto) vp_livephoto_restore_now(ctx);
        }
        return;
    }

    /* Stage STOPPING reply handling (exact v53g stop retry contract) */
    if (st == Z8_VOICE_ST_STOPPING) {
        if (ctx->payload[0] != 0u) {
            ctx->stage       = Z8_VOICE_ST_IDLE;
            ctx->active_clip = Z8_VOICE_CLIP_NONE;
            ctx->stop_req    = 0u;
            if (ctx->queued_clip != Z8_VOICE_CLIP_NONE) {
                uint32_t next_clip = (uint32_t)ctx->queued_clip;
                ctx->queued_clip = Z8_VOICE_CLIP_NONE;
                (void)vp_try_start_clip(ctx, next_clip);
            } else if (ctx->pending_restore_livephoto) {
                vp_livephoto_restore_now(ctx);
            }
            return;
        }
        if (now >= ctx->stage_t0_us && (now - ctx->stage_t0_us) < Z8_VOICE_STOP_RETRY_US) {
            return;
        }
        ctx->errors++;
        uint32_t svc = ctx->ops.audio_service_state ? ctx->ops.audio_service_state(ctx->ops.user) : 0u;
        if (svc != 2u || ctx->stop_retries >= 3u) {
            ctx->stage       = Z8_VOICE_ST_FAULT;
            ctx->queued_clip = Z8_VOICE_CLIP_NONE;
            if (ctx->pending_restore_livephoto) vp_livephoto_restore_now(ctx);
            return;
        }
        ctx->stop_retries++;
        memset(ctx->payload, 0, sizeof(ctx->payload));
        vp_post_msg(ctx, Z8_AUDIO_MSG_STOP);
        return;
    }

    /* Check stage-specific OK byte in reply payload (verified on Z8 C3.11) */
    int ok = 0;
    if (st == Z8_VOICE_ST_OPENING)       ok = (ctx->payload[0x14u] != 0u);
    else if (st == Z8_VOICE_ST_SETTING_OUT)  ok = (ctx->payload[0x1Cu] != 0u);
    else if (st == Z8_VOICE_ST_SETTING_RING) ok = (ctx->payload[0x15u] != 0u);
    else if (st == Z8_VOICE_ST_STARTING)     ok = (ctx->payload[0x14u] != 0u);

    if (ok && !ctx->stop_req) {
        memset(ctx->payload, 0, sizeof(ctx->payload));
        if (st == Z8_VOICE_ST_OPENING) {
            /* Stage 2: 0x43180017 Output/Volume (native 0x02000110 & 0x403DF4E4 route) */
            uint32_t vol = ctx->ops.read_volume ? ctx->ops.read_volume(ctx->ops.user) : 8u;
            uint8_t spk = 1u, hp = 0u, hdmi = 0u;
            if (ctx->ops.read_route) {
                ctx->ops.read_route(ctx->ops.user, &spk, &hp, &hdmi);
            }
            ctx->payload[4]  = spk ? 1u : 0u;
            ctx->payload[12] = hp ? 1u : 0u;
            ctx->payload[20] = hdmi ? 1u : 0u;
            memcpy(ctx->payload + 8,  &vol, 4u);
            memcpy(ctx->payload + 16, &vol, 4u);
            memcpy(ctx->payload + 24, &vol, 4u);
            ctx->stage = Z8_VOICE_ST_SETTING_OUT;
            vp_post_msg(ctx, Z8_AUDIO_MSG_OUTPUT);
            return;
        }
        if (st == Z8_VOICE_ST_SETTING_OUT) {
            /* Stage 3: 0x4318001A Ring buffer setup (5 x 192,000 B) */
            uint8_t *ring = (uint8_t *)0;
            uint32_t cap  = 0u;
            if (!ctx->ops.audio_ring_info ||
                !ctx->ops.audio_ring_info(ctx->ops.user, &ring, &cap) ||
                !ring || cap < Z8_PB_AUDIO_RING_BYTES) {
                ctx->errors++;
                vp_begin_stop(ctx);
                return;
            }
            uint64_t ring_va = (uint64_t)(uintptr_t)ring;
            uint32_t blk_sz  = Z8_PB_AUDIO_BLOCK_BYTES;
            uint32_t blks    = Z8_PB_AUDIO_BLOCKS;
            memcpy(ctx->payload + 0,  &ring_va, 8u);
            memcpy(ctx->payload + 8,  &blk_sz,  4u);
            memcpy(ctx->payload + 12, &blks,    4u);
            ctx->payload[0x14u] = 1u;
            ctx->stage = Z8_VOICE_ST_SETTING_RING;
            vp_post_msg(ctx, Z8_AUDIO_MSG_RING);
            return;
        }
        if (st == Z8_VOICE_ST_SETTING_RING) {
            /* Stage 4: 0x43180015 Start playback */
            uint64_t cb_va = (uint64_t)(uintptr_t)vp_audio_cb_trampoline;
            memcpy(ctx->payload + 8, &cb_va, 8u);
            ctx->stage = Z8_VOICE_ST_STARTING;
            vp_post_msg(ctx, Z8_AUDIO_MSG_START);
            return;
        }
        /* Stage STARTING succeeded -> now actively PLAYING! */
        __atomic_store_n(&ctx->ack_event, 0u, __ATOMIC_RELEASE);
        ctx->stage       = Z8_VOICE_ST_PLAYING;
        ctx->stage_t0_us = now;
        ctx->voice_plays++;
        return;
    }

    if (!ok) {
        ctx->errors++;
        uint32_t cid = ctx->active_clip;
        if (cid < Z8_VOICE_MAX_CLIPS && !ctx->stop_req) {
            vp_trigger_beep_fallback(ctx, cid, 1);
        }
    }
    vp_begin_stop(ctx);
}

/* ============================================================================
 * 6. Bare-Metal Nikon Z8 C3.11 Native Hardware Ops (Zero .data/.bss!)
 * ============================================================================ */

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_VOICE_HOST_TEST)

#define Z8_FN(addr, type) ((type)(uintptr_t)(addr))

static uint64_t native_now_us(void *user) {
    (void)user;
    uint64_t t, f;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
    if (!f) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}

static uint32_t native_audio_service_state(void *user) {
    (void)user;
    return *(const volatile uint32_t *)(uintptr_t)Z8_PB_AUDIO_SERVICE_VA;
}

static uint32_t native_audio_driver_state(void *user) {
    (void)user;
    return *(const volatile uint32_t *)(uintptr_t)Z8_PB_AUDIO_DRIVER_VA;
}

static int native_audio_ring_info(void *user, uint8_t **out_ring, uint32_t *out_capacity) {
    (void)user;
    uint64_t base = *(const volatile uint64_t *)(uintptr_t)Z8_PB_AUDIO_RING_VA;
    uint32_t cap  = *(const volatile uint32_t *)(uintptr_t)Z8_PB_AUDIO_CAPACITY_VA;
    if (cap < Z8_PB_AUDIO_RING_BYTES ||
        base < UINT64_C(0x0800000000) ||
        base > UINT64_C(0x0A40000000) - Z8_PB_AUDIO_RING_BYTES ||
        (base & 63u) != 0u) {
        *out_ring     = (uint8_t *)0;
        *out_capacity = 0u;
        return 0;
    }
    *out_ring     = (uint8_t *)(uintptr_t)base;
    *out_capacity = cap;
    return 1;
}

static void native_post_audio_msg(void *user, Z8AudioAppMsg *msg) {
    (void)user;
    Z8_FN(Z8_AUDIO_SVC_POST_VA, void (*)(void *))(msg);
}

static uint32_t native_read_volume(void *user) {
    (void)user;
    uint32_t vol = Z8_FN(Z8_AUDIO_SETTING_GET_VA, uint32_t (*)(uint32_t))(Z8_AUDIO_SETTING_VOL_ID);
    /* Floor to moderate speaker level (8/15) if playback volume was left at 0 while
     * Silent Photography is OFF and user explicitly enabled enrollment Voice/Tone guidance! */
    return (vol == 0u) ? 8u : vol;
}

static void native_read_route(void *user, uint8_t *out_speaker, uint8_t *out_headphone, uint8_t *out_hdmi) {
    (void)user;
    uint32_t hp   = (Z8_FN(Z8_AUDIO_CONN_STATE_VA, uint32_t (*)(uint32_t))(6u) == 2u) ? 1u : 0u;
    uint32_t hdmi = (Z8_FN(Z8_AUDIO_CONN_STATE_VA, uint32_t (*)(uint32_t))(4u) == 2u) ? 1u : 0u;
    *out_speaker   = (uint8_t)(!(hp || hdmi));
    *out_headphone = (uint8_t)hp;
    *out_hdmi      = (uint8_t)hdmi;
}

static int native_is_camera_muted(void *user) {
    (void)user;
    /* Strictly honor Nikon Silent Photography mode! (Playback vol==0 no longer silences explicit guide) */
    return (*(const volatile uint8_t *)(uintptr_t)Z8_SILENT_MODE_VA != 0u) ? 1 : 0;
}

static void native_beep_play(void *user, uint32_t tone) {
    (void)user;
    Z8_FN(Z8_AUDIO_BEEP_PLAY_VA, void (*)(uint32_t, void *))(tone, (void *)0);
}

static void native_flush_dcache(void *user, const void *addr, uint32_t bytes) {
    (void)user;
    const uint8_t *p = (const uint8_t *)addr;
    for (uint32_t i = 0u; i < bytes; i += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(p + i) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void native_publish_active_ctx(void *user, Z8VoiceCtx *ctx) {
    (void)user;
    __atomic_store_n((volatile uintptr_t *)(uintptr_t)Z8_VOICE_ACTIVE_CTX_VA,
                     (uintptr_t)ctx, __ATOMIC_RELEASE);
}

void z8_voice_get_native_ops(Z8VoiceHostOps *out_ops) {
    if (!out_ops) return;
    memset(out_ops, 0, sizeof(*out_ops));
    out_ops->now_us              = native_now_us;
    out_ops->audio_service_state = native_audio_service_state;
    out_ops->audio_driver_state  = native_audio_driver_state;
    out_ops->audio_ring_info     = native_audio_ring_info;
    out_ops->post_audio_msg      = native_post_audio_msg;
    out_ops->read_volume         = native_read_volume;
    out_ops->read_route          = native_read_route;
    out_ops->is_camera_muted     = native_is_camera_muted;
    out_ops->beep_play           = native_beep_play;
    out_ops->flush_dcache        = native_flush_dcache;
    out_ops->publish_active_ctx  = native_publish_active_ctx;
    /* Caller wires livephoto_suspend & livephoto_is_active to live_ui_set_standby_pause / live_status */
}

#endif /* __aarch64__ && !HOST_TEST */
