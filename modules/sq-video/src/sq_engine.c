/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.16 Pure-EL1 Slow & Quick Motion (S&Q) Engine.
 *
 * Linked strictly in .ext_menu (0x401B0000..0x401E2000).
 * ZERO writable .data/.bss globals, strict scalar (-mgeneral-regs-only),
 * 0 FP/NEON, 0 Q-spills, 0 Split LL/SC.
 *
 * Compiles cleanly both for bare-metal AArch64 EL1 and for host ASan+UBSan
 * unit tests (-DV71R7_HOST_TEST).
 */
#include "sq_engine.h"
#if !defined(V71R7_HOST_TEST) || defined(Z8_HIL_HOST_TEST)
#include "z8_hil_ctrl.h"
#endif
#include "ext_menu.h"
#include "fp_f2_ui.h"
#include "z8_ai_ui_abi.h"
#include "sq_icon_assets.h"
#include "sq_tiles.h"
_Static_assert(SQ_ICON_W_RIGHT == 52 && SQ_ICON_H_PILL == 28 && SQ_ICON_PILLS == 11,
               "S&Q atlas layout mismatch");
#include "sq_imenu_pngs.h"
#include <string.h>

/* ============================================================================
 * 0. 16 Dial-Capable Body Buttons in Native g2 Custom Controls (Page 0x1F6)
 * ============================================================================
 * Verified directly against Z8 C3.11 tables 0x42b10c10 & MCU decoder 0x41020800..0x41020F80.
 */
static const Z8SqG2BtnInfo k_sq_g2_buttons[Z8_SQ_G2_BTN_COUNT] = {
    /* bit  0 */ {  0u, 0x3264u, UINT32_C(0x02001783), 0u, UINT32_C(0x00004000), 0x10d5u, 0u, "Fn1"   },
    /* bit  1 */ {  1u, 0x3265u, UINT32_C(0x02001785), 2u, UINT32_C(0x00004000), 0x10d7u, 0u, "Fn2"   },
    /* bit  2 */ {  2u, 0x3271u, UINT32_C(0x02001a49), 1u, UINT32_C(0x02000000), 0x05fcu, 0u, "V-Fn"  },
    /* bit  3 */ {  4u, 0x358du, UINT32_C(0x020017d1), 2u, UINT32_C(0x00002000), 0x1335u, 0u, "Fn3"   },
    /* bit  4 */ {  5u, 0x3268u, UINT32_C(0x02001787), 0u, UINT32_C(0x00200000), 0x1771u, 0u, "AF-ON" },
    /* bit  5 */ {  6u, 0x3583u, UINT32_C(0x02001789), 2u, UINT32_C(0x00008000), 0x1772u, 0u, "Sub-C" },
    /* bit  6 */ {  7u, 0x3610u, UINT32_C(0x02001c27), 2u, UINT32_C(0x00100000), 0x174du, 0u, "DISP"  },
    /* bit  7 */ {  9u, 0x36acu, UINT32_C(0x02006307), 1u, UINT32_C(0x00000002), 0x1768u, 0u, "Play"  },
    /* bit  8 */ { 10u, 0x3273u, UINT32_C(0x02001a58), 1u, UINT32_C(0x00000100), 0x1776u, 0u, "V-MS"  },
    /* bit  9 */ { 11u, 0x3272u, UINT32_C(0x02001a55), 0u, UINT32_C(0x00100000), 0x1775u, 0u, "V-AF"  },
    /* bit 10 */ { 12u, 0x3611u, UINT32_C(0x02001afb), 1u, UINT32_C(0x00002000), 0x10ddu, 0u, "REC"   },
    /* bit 11 */ { 13u, 0x3613u, UINT32_C(0x02001afc), 0u, UINT32_C(0x00000400), 0x174eu, 0u, "+/-"   },
    /* bit 12 */ { 14u, 0x3612u, UINT32_C(0x02001afd), 1u, UINT32_C(0x20000000), 0x174fu, 0u, "ISO"   },
    /* bit 13 */ { 17u, 0x36adu, UINT32_C(0x02006308), 1u, UINT32_C(0x40000000), 0x1337u, 0u, "WB"    },
    /* bit 14 */ { 18u, 0x36aeu, UINT32_C(0x02006309), 0u, UINT32_C(0x00800000), 0x1103u, 0u, "BKT"   },
    /* bit 15 */ { 19u, 0x3713u, UINT32_C(0x0200780b), 1u, UINT32_C(0x08000000), 0x1850u, 0u, "Rel"   },
};

int z8_sq_g2_find_by_row(uint32_t row_idx) {
    for (uint32_t i = 0u; i < Z8_SQ_G2_BTN_COUNT; ++i) {
        if (k_sq_g2_buttons[i].row_idx == row_idx) return (int)i;
    }
    return -1;
}

const Z8SqG2BtnInfo *z8_sq_g2_btn_info(uint32_t g2_bit) {
    if (g2_bit >= Z8_SQ_G2_BTN_COUNT) return NULL;
    return &k_sq_g2_buttons[g2_bit];
}

/* ============================================================================
 * 1. Pure Mode Tables & Dual-Slot CRC32 Config Codec v2 (Host-Tested)
 * ============================================================================ */
int z8_sq_mode_is_slow(uint32_t mode) {
    return (mode >= Z8_SQ_MODE_SLOW_24P && mode <= Z8_SQ_MODE_SLOW_60P);
}

int z8_sq_mode_is_fast(uint32_t mode) {
    return (mode >= Z8_SQ_MODE_FAST_2X && mode <= Z8_SQ_MODE_FAST_30X);
}

uint32_t z8_sq_mode_stride(uint32_t mode) {
    switch (mode) {
    case Z8_SQ_MODE_FAST_2X:  return 2u;
    case Z8_SQ_MODE_FAST_4X:  return 4u;
    case Z8_SQ_MODE_FAST_8X:  return 8u;
    case Z8_SQ_MODE_FAST_12X: return 12u;
    case Z8_SQ_MODE_FAST_24X: return 24u;
    case Z8_SQ_MODE_FAST_30X: return 30u;
    default:                  return 1u;
    }
}

int z8_sq_mode_target_fps(uint32_t mode, uint32_t *num_out, uint32_t *den_out) {
    uint32_t num = 0u, den = 0u;
    switch (mode) {
    case Z8_SQ_MODE_SLOW_24P: num = 24000u; den = 1001u; break;
    case Z8_SQ_MODE_SLOW_25P: num = 25000u; den = 1000u; break;
    case Z8_SQ_MODE_SLOW_30P: num = 30000u; den = 1001u; break;
    case Z8_SQ_MODE_SLOW_50P: num = 50000u; den = 1000u; break;
    case Z8_SQ_MODE_SLOW_60P: num = 60000u; den = 1001u; break;
    default: return 0;
    }
    if (num_out) *num_out = num;
    if (den_out) *den_out = den;
    return 1;
}

uint32_t z8_sq_fps_enum_to_cap_fps(uint32_t fps_enum) {
    static const uint8_t k_fps_tbl[7] = { 120u, 100u, 60u, 50u, 30u, 25u, 24u };
    return (fps_enum < 7u) ? (uint32_t)k_fps_tbl[fps_enum] : 0u;
}

uint32_t z8_sq_valid_mask_for_cap_fps(uint32_t cap_fps) {
    switch (cap_fps) {
    case 120u: return UINT32_C(0x0FEB); /* NTSC: Off + Slow 24/30/60p + Fast 2x..30x */
    case 100u: return UINT32_C(0x0FD5); /* PAL:  Off + Slow 25/50p    + Fast 2x..30x */
    case 60u:  return UINT32_C(0x0FCB); /* NTSC: Off + Slow 24/30p    + Fast 2x..30x */
    case 50u:  return UINT32_C(0x0FC5); /* PAL:  Off + Slow 25p       + Fast 2x..30x */
    case 30u:  return UINT32_C(0x0FC3); /* NTSC: Off + Slow 24p       + Fast 2x..30x */
    case 25u:  return Z8_SQ_MASK_BASE;  /* PAL:  Off                  + Fast 2x..30x */
    case 24u:  return Z8_SQ_MASK_BASE;  /* NTSC: Off                  + Fast 2x..30x */
    default:   return Z8_SQ_MASK_ALL;   /* Unknown/uninitialized -> fail-safe all 12 */
    }
}

uint32_t z8_sq_clamp_mode(uint32_t mode, uint32_t valid_mask) {
    if (mode >= Z8_SQ_MODE_COUNT) return Z8_SQ_MODE_OFF;
    if (valid_mask == 0u) valid_mask = Z8_SQ_MASK_ALL;
    if (mode == Z8_SQ_MODE_OFF || (valid_mask & (1u << mode)) != 0u) return mode;
    if (z8_sq_mode_is_slow(mode)) {
        if ((valid_mask & Z8_SQ_MASK_SLOW_ALL) == 0u) return Z8_SQ_MODE_OFF;
        /* Prefer highest valid Slow mode with target_fps <= old_target_fps */
        for (uint32_t m = mode - 1u; m >= Z8_SQ_MODE_SLOW_24P; --m) {
            if ((valid_mask & (1u << m)) != 0u) return m;
        }
        /* Else lowest valid Slow mode (e.g. Slow 24p switching into PAL 50p/100p -> Slow 25p) */
        for (uint32_t m = mode + 1u; m <= Z8_SQ_MODE_SLOW_60P; ++m) {
            if ((valid_mask & (1u << m)) != 0u) return m;
        }
    }
    return Z8_SQ_MODE_OFF;
}

static uint32_t sq_raw_crc(const void *raw32) {
    uint8_t raw[EXT_SQ_CFG_BYTES];
    memcpy(raw, raw32, sizeof(raw));
    raw[12] = raw[13] = raw[14] = raw[15] = 0u;
    return ext_crc32_ieee(raw, EXT_SQ_CFG_BYTES);
}

void ext_sq_cfg_default(ExtSqCfg *c) {
    memset(c, 0, sizeof(*c));
    c->mode         = (uint8_t)Z8_SQ_MODE_OFF;
    c->mute_on      = 1u;
    c->master_on    = 1u;
    c->g1_slot_mask = 0u;
    for (uint32_t b = 0u; b < 4u; ++b) c->g2_btn_mask[b] = 0u;
    ext_sq_cfg_finalize(c, 0u);
}

void ext_sq_cfg_finalize(ExtSqCfg *c, uint32_t seq) {
    c->magic        = EXT_SQ_CFG_MAGIC;
    c->version      = EXT_SQ_CFG_VERSION;
    c->bytes        = EXT_SQ_CFG_BYTES;
    c->seq          = seq;
    if (c->mode >= Z8_SQ_MODE_COUNT) c->mode = (uint8_t)Z8_SQ_MODE_OFF;
    c->mute_on      = c->mute_on ? 1u : 0u;
    c->master_on    = c->master_on ? 1u : 0u;
    c->reserved0    = 0u;
    c->g1_slot_mask &= 0x0FFFu;
    c->reserved1    = 0u;
    c->crc32        = 0u;
    c->crc32        = sq_raw_crc(c);
}

int ext_sq_cfg_valid(const ExtSqCfg *c) {
    if (!c) return 0;
    if (c->magic != EXT_SQ_CFG_MAGIC || c->version != EXT_SQ_CFG_VERSION ||
        c->bytes != EXT_SQ_CFG_BYTES)
        return 0;
    if (c->mode >= Z8_SQ_MODE_COUNT || c->mute_on > 1u || c->master_on > 1u ||
        c->reserved0 != 0u || (c->g1_slot_mask & ~0x0FFFu) != 0u || c->reserved1 != 0u)
        return 0;
    return c->crc32 == sq_raw_crc(c);
}

int ext_sq_cfg_decode_compat(const void *raw32, ExtSqCfg *out) {
    if (!raw32 || !out) return 0;
    ExtSqCfg tmp;
    memcpy(&tmp, raw32, sizeof(tmp));
    if (ext_sq_cfg_valid(&tmp)) {
        *out = tmp;
        return 1;
    }
    /* Auto-migrate valid C 4.15 v1 config: preserve mode & mute_on, master_on=1,
     * zero g1/g2 masks so upgrading never hijacks any stock button or tile. */
    const uint8_t *b = (const uint8_t *)raw32;
    uint32_t magic, seq, crc;
    uint16_t ver, bytes;
    memcpy(&magic, b + 0u, 4u);
    memcpy(&ver,   b + 4u, 2u);
    memcpy(&bytes, b + 6u, 2u);
    memcpy(&seq,   b + 8u, 4u);
    memcpy(&crc,   b + 12u, 4u);
    if (magic != EXT_SQ_CFG_MAGIC || ver != EXT_SQ_CFG_VERSION_V1 || bytes != EXT_SQ_CFG_BYTES)
        return 0;
    if (b[16] >= Z8_SQ_MODE_COUNT || b[17] > 1u || b[18] >= 5u || b[19] > 1u)
        return 0;
    for (uint32_t i = 20u; i < 32u; ++i)
        if (b[i] != 0u) return 0;
    if (crc != sq_raw_crc(raw32)) return 0;

    ext_sq_cfg_default(out);
    out->mode      = b[16];
    out->mute_on   = b[17];
    out->master_on = 1u;
    ext_sq_cfg_finalize(out, seq);
    return 1;
}

/* ============================================================================
 * 2. Runtime State Control (Fixed DRAM 0xA1171B800, Lock-Free Atomic)
 * ============================================================================ */
static void sq_ensure_init(volatile Z8SqRuntimeState *st) {
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != EXT_SQ_CFG_MAGIC) {
        /* Preserve sq_video_ui_ctx if already allocated before boot probe */
        uint64_t saved_ui_ctx = st->sq_video_ui_ctx;
        for (uint32_t i = 0u; i < sizeof(Z8SqRuntimeState) / 4u; ++i)
            ((volatile uint32_t *)st)[i] = 0u;
        st->mute_on         = 1u;
        st->master_on       = 1u;
        st->active_stride   = 1u;
        st->sq_video_ui_ctx = saved_ui_ctx;
        st->valid_mode_mask = Z8_SQ_MASK_ALL;
        st->cached_cap_fps  = 0u;
        __atomic_store_n(&st->magic, EXT_SQ_CFG_MAGIC, __ATOMIC_RELEASE);
    }
}

int z8_sq_is_enabled(void) {
    if (!z8_nf_mod_enabled(Z8_NF_MOD_SQ)) return 0;
    const volatile Z8SqRuntimeState *st = z8_sq_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != EXT_SQ_CFG_MAGIC) return 0;
    return __atomic_load_n(&st->master_on, __ATOMIC_ACQUIRE) != 0u;
}

static void sq_refresh_diag_mirrors(volatile Z8SqRuntimeState *st) {
    uint32_t bank = __atomic_load_n(&st->active_bank, __ATOMIC_ACQUIRE) & 3u;
    uint32_t g2m  = __atomic_load_n(&st->g2_btn_mask[bank], __ATOMIC_ACQUIRE);
    uint32_t g1m  = __atomic_load_n(&st->g1_slot_mask, __ATOMIC_ACQUIRE);
    __atomic_store_n(&st->hotkey, g2m, __ATOMIC_RELEASE);
    __atomic_store_n(&st->imenu_on, g1m ? 1u : 0u, __ATOMIC_RELEASE);
}

void z8_sq_runtime_apply_v2(const ExtSqCfg *cfg) {
    if (!cfg) return;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    sq_ensure_init(st);
    uint32_t mode = (cfg->mode < Z8_SQ_MODE_COUNT) ? (uint32_t)cfg->mode : Z8_SQ_MODE_OFF;
    uint32_t master = cfg->master_on ? 1u : 0u;
    __atomic_store_n(&st->mode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&st->mute_on, 1u, __ATOMIC_RELEASE); /* r104: always mute during S&Q */
    __atomic_store_n(&st->master_on, master, __ATOMIC_RELEASE);
    __atomic_store_n(&st->g1_slot_mask, (uint32_t)(cfg->g1_slot_mask & 0x0FFFu), __ATOMIC_RELEASE);
    for (uint32_t b = 0u; b < 4u; ++b) {
        __atomic_store_n(&st->g2_btn_mask[b], (uint32_t)cfg->g2_btn_mask[b], __ATOMIC_RELEASE);
    }
    if (mode == Z8_SQ_MODE_OFF || !master) {
        __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
        __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
    }
    if (!master) {
        __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->f6_latch_active, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->f6_latch_ticks, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->held_btn_mask, 0u, __ATOMIC_RELEASE);
    }
    sq_refresh_diag_mirrors(st);
}

void z8_sq_runtime_set_master(uint32_t master_on) {
    volatile Z8SqRuntimeState *st = z8_sq_state();
    sq_ensure_init(st);
    uint32_t m = master_on ? 1u : 0u;
    __atomic_store_n(&st->master_on, m, __ATOMIC_RELEASE);
    if (!m) {
        __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
        __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->f6_latch_active, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->f6_latch_ticks, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->held_btn_mask, 0u, __ATOMIC_RELEASE);
    }
}

void z8_sq_runtime_set_mode_mute(uint32_t mode, uint32_t mute_on) {
    (void)mute_on;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    sq_ensure_init(st);
    if (mode >= Z8_SQ_MODE_COUNT) mode = Z8_SQ_MODE_OFF;
    __atomic_store_n(&st->mode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&st->mute_on, 1u, __ATOMIC_RELEASE); /* r104: hardcoded audio mute */
    if (mode == Z8_SQ_MODE_OFF) {
        __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
        __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
    }
}

void z8_sq_runtime_set_g2_binding(uint32_t bank, uint32_t g2_bit, int bind) {
    if (g2_bit >= Z8_SQ_G2_BTN_COUNT) return;
    bank &= 3u;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    sq_ensure_init(st);
    uint32_t bit = 1u << g2_bit;
    uint32_t cur = __atomic_load_n(&st->g2_btn_mask[bank], __ATOMIC_ACQUIRE);
    uint32_t nxt = bind ? (cur | bit) : (cur & ~bit);
    if (nxt != cur) {
        __atomic_store_n(&st->g2_btn_mask[bank], nxt, __ATOMIC_RELEASE);
        sq_refresh_diag_mirrors(st);
        __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_SAVE_SQ, __ATOMIC_RELEASE);
    }
}

void z8_sq_runtime_set_g1_binding(uint32_t slot, int bind) {
    if (slot >= Z8_SQ_G1_SLOT_COUNT) return;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    sq_ensure_init(st);
    uint32_t bit = 1u << slot;
    uint32_t cur = __atomic_load_n(&st->g1_slot_mask, __ATOMIC_ACQUIRE);
    uint32_t nxt = bind ? (cur | bit) : (cur & ~bit);
    if (nxt != cur) {
        __atomic_store_n(&st->g1_slot_mask, nxt, __ATOMIC_RELEASE);
        sq_refresh_diag_mirrors(st);
        __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_SAVE_SQ, __ATOMIC_RELEASE);
    }
}

void z8_sq_runtime_reset_dormant(void) {
    volatile Z8SqRuntimeState *st = z8_sq_state();
    uint64_t saved_ui_ctx = st->sq_video_ui_ctx;
    for (uint32_t i = 0u; i < sizeof(Z8SqRuntimeState) / 4u; ++i)
        ((volatile uint32_t *)st)[i] = 0u;
    st->sq_video_ui_ctx = saved_ui_ctx;
    __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&st->valid_mode_mask, Z8_SQ_MASK_ALL, __ATOMIC_RELEASE);
}

/* ============================================================================
 * 3. Platform Abstractions (Bare-Metal EL1 vs Host ASan+UBSan Unit Tests)
 * ============================================================================ */
int z8_sq_is_imenu_page_id(uint32_t page_id) {
    return page_id == Z8_SQ_IMENU_PAGE_LAND || page_id == Z8_SQ_IMENU_PAGE_PORT;
}

#ifdef V71R7_HOST_TEST
extern uint32_t z8_sq_host_movie_mode;
extern uint32_t z8_sq_host_liveview_ok;
extern uint32_t z8_sq_host_rec_state;
extern uint32_t z8_sq_host_native_orient;
extern uint32_t z8_sq_host_portrait_gate;
extern uint32_t z8_sq_host_imenu_open;
extern uint32_t z8_sq_host_imenu_mode_id;
extern uint32_t z8_sq_host_imenu_slot;
extern int16_t  z8_sq_host_g1_slot;
extern uint32_t z8_sq_host_get_setting(uint32_t setting_id);
extern uint32_t z8_sq_host_pb_play_codec;
extern uint32_t z8_sq_host_pb_mp4_codec;
extern uint32_t z8_sq_host_pb_mp4_w;
extern uint32_t z8_sq_host_pb_mp4_h;
extern uint32_t z8_sq_host_pb_mp4_ctts_state;

static inline int sq_is_movie_mode(void) { return z8_sq_host_movie_mode != 0u; }
static inline uint32_t sq_read_native_orient(void) { return z8_sq_host_native_orient; }
static inline uint32_t sq_read_portrait_gate(void) { return z8_sq_host_portrait_gate; }
static inline uint32_t sq_read_rec_state(void) { return z8_sq_host_rec_state; }
static inline int sq_in_video_liveview_standby(void) {
    return z8_sq_host_movie_mode != 0u && z8_sq_host_liveview_ok != 0u &&
           z8_sq_host_rec_state == 0u && z8_sq_host_imenu_open == 0u;
}
static inline uint32_t sq_read_imenu_mode_id(void) { return z8_sq_host_imenu_mode_id; }
static inline uint32_t sq_read_imenu_slot(void) { return z8_sq_host_imenu_slot; }
static inline int sq_is_imenu_page_top(void) { return z8_sq_host_imenu_open != 0u; }
static inline int16_t sq_read_g1_slot(void) { return z8_sq_host_g1_slot; }
static inline uint32_t sq_rom_get_setting(uint32_t id) { return z8_sq_host_get_setting(id); }
static inline int sq_valid_ram_ptr(uintptr_t a, uint32_t sz) { (void)sz; return a != 0u; }
static inline uint32_t sq_read_pb_play_codec(void) { return z8_sq_host_pb_play_codec; }
static inline uint32_t sq_read_pb_mp4_codec(void)  { return z8_sq_host_pb_mp4_codec; }
static inline uint32_t sq_read_pb_mp4_w(void)      { return z8_sq_host_pb_mp4_w; }
static inline uint32_t sq_read_pb_mp4_h(void)      { return z8_sq_host_pb_mp4_h; }
static inline uint32_t sq_read_pb_mp4_ctts(void)   { return z8_sq_host_pb_mp4_ctts_state; }
#else
static inline int sq_is_movie_mode(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA03BD062C) != 0u;
}
static inline uint32_t sq_read_native_orient(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA03228244);
}
static inline uint32_t sq_read_portrait_gate(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_NF_PORTRAIT_GATE_VA;
}
static inline uint32_t sq_read_rec_state(void) {
    uint32_t a = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA031B6038);
    uint32_t b = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA031C1818);
    return a | b;
}
static inline uint32_t sq_read_imenu_mode_id(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA032F82A4);
}
static inline uint32_t sq_read_imenu_slot(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA032F84D4);
}
static inline int16_t sq_read_g1_slot(void) {
    return *(const volatile int16_t *)(uintptr_t)UINT64_C(0xA032FA108);
}
static inline uint32_t sq_rom_get_setting(uint32_t id) {
    return ((uint32_t (*)(uint32_t))(uintptr_t)UINT64_C(0x403EC398))(id);
}
static inline int sq_valid_ram_ptr(uintptr_t a, uint32_t sz) {
    return a >= UINT64_C(0xA00000000) && a <= UINT64_C(0xA40000000) - sz && !(a & 7u);
}
/* Playback engine MoviePlayCfg at 0xA031957E8 (+0x04 = codec: 0=H.264/AVC, 1=HEVC)
 * and MP4 demuxer open info at 0xA0319F270 (populated by 0x40CFC110, cleared by
 * 0x40CFB470): +0x00=mp4_codec (0=avcC), +0x08=width, +0x0C=height,
 * +0x30=ctts_stss_state (2=both 'ctts'&'stss', 1='stss' only, 0=none). */
static inline uint32_t sq_read_pb_play_codec(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA031957EC);
}
static inline uint32_t sq_read_pb_mp4_codec(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA0319F270);
}
static inline uint32_t sq_read_pb_mp4_w(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA0319F278);
}
static inline uint32_t sq_read_pb_mp4_h(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA0319F27C);
}
static inline uint32_t sq_read_pb_mp4_ctts(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA0319F2A0);
}
static inline void *sq_current_page_ptr(void) {
    return ((void *(*)(void))(uintptr_t)UINT64_C(0x403DBDB4))();
}
static inline int sq_is_imenu_page_top(void) {
    void *pg = sq_current_page_ptr();
    if (!sq_valid_ram_ptr((uintptr_t)pg, 0x60u)) return 0;
    uint32_t pid = (*(const volatile uint32_t *)pg) >> 16u;
    return z8_sq_is_imenu_page_id(pid);
}
static inline int sq_in_video_liveview_standby(void) {
    if (!sq_is_movie_mode()) return 0;
    if (sq_is_imenu_page_top()) return 0;
    uintptr_t v = *(const volatile uintptr_t *)(uintptr_t)UINT64_C(0xA032280C8);
    if (!sq_valid_ram_ptr(v, 0x100u)) return 0;
    uint32_t vid = *(const volatile uint32_t *)(v + 0x54u) & 0xFFFFu;
    uint32_t vst = *(const volatile uint32_t *)(v + 0xD0u);
    if (vid != 0x3u || vst != 1u) return 0;
    if (sq_read_rec_state() != 0u) return 0;
    return 1;
}
static inline uint64_t sq_now_us(void) {
    uint64_t t, f;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
    if (!f) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}
static inline int sq_quiesced(void) {
    return __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_NF_STANDBY_QUIESCE_VA,
                           __ATOMIC_ACQUIRE) != 0u;
}
#endif

/* Read active Nikon Z8 video capture FPS via verified ROM setting IDs
 * (ROM 0x40570198 + table 0x42B22170 + Page 0x10C table 0x42B1FAE0). */
static uint32_t sq_read_video_cap_fps(void) {
    static const uint32_t k_fps_sids[6] = {
        Z8_SQ_VIDEO_FPS_H264_ID,    /* 1: H.264 8-bit (MP4) */
        Z8_SQ_VIDEO_FPS_H265_8_ID,  /* 2: H.265 8-bit (MOV) */
        Z8_SQ_VIDEO_FPS_H265_10_ID, /* 3: H.265 10-bit (MOV) */
        Z8_SQ_VIDEO_FPS_PR422_ID,   /* 4: ProRes 422 HQ 10-bit (MOV) */
        Z8_SQ_VIDEO_FPS_PRRAW_ID,   /* 5: ProRes RAW HQ 12-bit (MOV) */
        Z8_SQ_VIDEO_FPS_NRAW_ID,    /* 6: N-RAW 12-bit (NEV) */
    };
    uint32_t ft = sq_rom_get_setting(Z8_SQ_VIDEO_FILETYPE_ID);
    if (ft < 1u || ft > 6u) return 0u; /* unknown -> fail-safe 0x0FFF */
    uint32_t fps_enum = sq_rom_get_setting(k_fps_sids[ft - 1u]);
    if (ft == 1u && sq_rom_get_setting(Z8_SQ_VIDEO_SLOW_H264_ID) != 0u) {
        /* Stock Nikon 1080p x4/x5 slow-motion already slows capture; disallow S&Q Slow stacking. */
        return (fps_enum == 5u) ? 25u : 24u;
    }
    return z8_sq_fps_enum_to_cap_fps(fps_enum);
}

/* Safe ONLY on normal OS/GUI threads (NEVER inside sq_on_key_decode!).
 * Refreshes active Custom Settings Bank, f6 Release-button-to-use-dial flag,
 * capture FPS & TV-standard valid_mode_mask (with Sony-style smart clamping),
 * and self-heals g2/g1 masks whenever the user reassigns a button or tile to a
 * stock Nikon function. */
void z8_sq_sync_native_state(void) {
    if (!z8_nf_mod_enabled(Z8_NF_MOD_SQ)) return;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != EXT_SQ_CFG_MAGIC) return;

    uint32_t bank = sq_rom_get_setting(Z8_SQ_BANK_SETTING_ID) & 3u;
    uint32_t f6   = sq_rom_get_setting(Z8_SQ_F6_SETTING_ID) ? 1u : 0u;
    __atomic_store_n(&st->active_bank, bank, __ATOMIC_RELEASE);
    __atomic_store_n(&st->f6_on, f6, __ATOMIC_RELEASE);

    int dirty = 0;

    uint32_t cap_fps    = sq_read_video_cap_fps();
    uint32_t valid_mask = z8_sq_valid_mask_for_cap_fps(cap_fps);
    __atomic_store_n(&st->cached_cap_fps, cap_fps, __ATOMIC_RELEASE);
    __atomic_store_n(&st->valid_mode_mask, valid_mask, __ATOMIC_RELEASE);

    uint32_t cur_mode = __atomic_load_n(&st->mode, __ATOMIC_ACQUIRE);
    uint32_t clamped  = z8_sq_clamp_mode(cur_mode, valid_mask);
    if (clamped != cur_mode) {
        __atomic_store_n(&st->mode, clamped, __ATOMIC_RELEASE);
        if (clamped == Z8_SQ_MODE_OFF) {
            __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
            __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
        }
        dirty = 1;
    }
    uint32_t g2m = __atomic_load_n(&st->g2_btn_mask[bank], __ATOMIC_ACQUIRE);
    if (g2m != 0u) {
        uint32_t next_g2m = g2m;
        for (uint32_t b = 0u; b < Z8_SQ_G2_BTN_COUNT; ++b) {
            if ((g2m & (1u << b)) == 0u) continue;
            if (sq_rom_get_setting(k_sq_g2_buttons[b].setting_id) != 0u) {
                next_g2m &= ~(1u << b);
            }
        }
        if (next_g2m != g2m) {
            __atomic_store_n(&st->g2_btn_mask[bank], next_g2m, __ATOMIC_RELEASE);
            dirty = 1;
        }
    }

    uint32_t g1m = __atomic_load_n(&st->g1_slot_mask, __ATOMIC_ACQUIRE);
    if (g1m != 0u) {
        uint32_t next_g1m = g1m;
        for (uint32_t s = 0u; s < Z8_SQ_G1_SLOT_COUNT; ++s) {
            if ((g1m & (1u << s)) == 0u) continue;
            if (sq_rom_get_setting(Z8_SQ_G1_SETTING_BASE + s) != Z8_SQ_G1_DISABLE_VAL) {
                next_g1m &= ~(1u << s);
            }
        }
        if (next_g1m != g1m) {
            __atomic_store_n(&st->g1_slot_mask, next_g1m, __ATOMIC_RELEASE);
            dirty = 1;
        }
    }

    sq_refresh_diag_mirrors(st);
    if (dirty) {
        __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_SAVE_SQ, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * 4. Video-Mode OSD Status & 0/90/270-deg Auto-Rotating RGBA8 Compositor
 * ============================================================================ */
uint32_t z8_sq_osd_status(void) {
    if (!z8_sq_is_enabled()) return 0u;
    const volatile Z8SqRuntimeState *st = z8_sq_state();
    uint32_t mode = __atomic_load_n(&st->mode, __ATOMIC_ACQUIRE);
    if (mode >= Z8_SQ_MODE_COUNT) mode = Z8_SQ_MODE_OFF;
    uint32_t hold = __atomic_load_n(&st->dial_ui_active, __ATOMIC_ACQUIRE) ? Z8_SQ_OSD_HOLD_BIT : 0u;
    if (mode == Z8_SQ_MODE_OFF && !hold) return 0u;
    return Z8_SQ_OSD_FLAG | hold | mode;
}

uint32_t z8_sq_effective_orient(void) {
    volatile Z8SqRuntimeState *st = z8_sq_state();
    if (!z8_nf_ctrl()->safe_bypass && sq_is_movie_mode() && sq_read_rec_state() != 0u) {
        if (!__atomic_load_n(&st->rec_lock_active, __ATOMIC_ACQUIRE)) {
            uint32_t pose = sq_read_native_orient();
            __atomic_store_n(&st->rec_lock_pose, pose, __ATOMIC_RELEASE);
            __atomic_store_n(&st->rec_lock_active, 1u, __ATOMIC_RELEASE);
        }
        return __atomic_load_n(&st->rec_lock_pose, __ATOMIC_ACQUIRE);
    }
    if (__atomic_load_n(&st->rec_lock_active, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&st->rec_lock_active, 0u, __ATOMIC_RELEASE);
    }
    return sq_read_native_orient();
}

uint32_t z8_sq_osd_pose_rot(uint32_t vw, uint32_t vh) {
    if (vw > 0u && vh > 0u && vw < vh) return Z8_SQ_OSD_ROT_PORT_UP;
    if (sq_read_portrait_gate() != 0u) {
        uint32_t pose = z8_sq_effective_orient();
        if (pose == 1u) return Z8_SQ_OSD_ROT_CW90;
        if (pose == 2u) return Z8_SQ_OSD_ROT_CCW270;
    }
    return Z8_SQ_OSD_ROT_LAND;
}

static inline void sq_eval_pixel(uint32_t sx, uint32_t sy,
                                 const uint8_t *hdr_src, const uint8_t *pill_src,
                                 uint32_t hr, uint32_t hg, uint32_t hb,
                                 int hold_active, uint8_t out[4]) {
    if (sx < SQ_ICON_W_LEFT) {
        uint32_t v = k_sq_icon_left[sy * SQ_ICON_W_LEFT + sx];
        uint8_t c = (uint8_t)((v >> 4u) * 17u);
        uint8_t a = (uint8_t)((v & 15u) * 17u);
        out[0] = c; out[1] = c; out[2] = c; out[3] = a;
    } else if (sy < SQ_ICON_H_HDR) {
        uint32_t v = hdr_src[sy * SQ_ICON_W_RIGHT + (sx - SQ_ICON_W_LEFT)];
        uint32_t t4 = v >> 4u;
        uint8_t a = (uint8_t)((v & 15u) * 17u);
        out[0] = (uint8_t)((hr * t4 + 7u) / 15u);
        out[1] = (uint8_t)((hg * t4 + 7u) / 15u);
        out[2] = (uint8_t)((hb * t4 + 7u) / 15u);
        out[3] = a;
    } else {
        uint32_t x = sx - SQ_ICON_W_LEFT, y = sy - SQ_ICON_H_HDR;
        uint32_t tile = pill_src[(y >> 2u) * 13u + (x >> 2u)];
        uint32_t v = sq_tiles[tile][(y & 3u) * 4u + (x & 3u)];
        uint32_t c = (v >> 4u) * 17u;
        uint8_t a = (uint8_t)((v & 15u) * 17u);
        if (hold_active) {
            /* Active Press+Dial / f6 highlight: Nikon Selection Yellow (#FFE040) on white pill,
             * preserving pure black text & crisp anti-aliased edges! */
            out[0] = (uint8_t)c;
            out[1] = (uint8_t)((c * 224u + 127u) / 255u);
            out[2] = (uint8_t)((c * 64u + 127u) / 255u);
        } else {
            out[0] = (uint8_t)c;
            out[1] = (uint8_t)c;
            out[2] = (uint8_t)c;
        }
        out[3] = a;
    }
}

void z8_sq_osd_compose_rotated_rgba(uint32_t sq_status, uint32_t rot_mode, uint8_t *rgba_out) {
    if (!rgba_out) return;
    uint32_t mode = sq_status & 0xFFu;
    int hold_active = (sq_status & Z8_SQ_OSD_HOLD_BIT) != 0u;
    if (mode > SQ_ICON_PILLS || (mode == 0u && !hold_active)) {
        memset(rgba_out, 0, SQ_ICON_W * SQ_ICON_H * 4u);
        return;
    }

    const uint8_t *hdr_src;
    const uint8_t *pill_src;
    uint32_t hr, hg, hb;
    if (mode == 0u) {
        hdr_src  = k_sq_icon_hdr_off;
        pill_src = sq_tile_ids[0];
        hr = SQ_ICON_OFF_R; hg = SQ_ICON_OFF_G; hb = SQ_ICON_OFF_B;
    } else {
        int is_slow = z8_sq_mode_is_slow(mode);
        hdr_src  = is_slow ? k_sq_icon_hdr_slow : k_sq_icon_hdr_fast;
        pill_src = sq_tile_ids[mode];
        hr = is_slow ? SQ_ICON_GOLD_R : SQ_ICON_CYAN_R;
        hg = is_slow ? SQ_ICON_GOLD_G : SQ_ICON_CYAN_G;
        hb = is_slow ? SQ_ICON_GOLD_B : SQ_ICON_CYAN_B;
    }

    if (rot_mode == Z8_SQ_OSD_ROT_CW90) {
        for (uint32_t sy = 0u; sy < SQ_ICON_H; ++sy) {
            uint32_t dx = (SQ_ICON_H - 1u) - sy;
            for (uint32_t sx = 0u; sx < SQ_ICON_W; ++sx) {
                uint32_t dy = sx;
                uint8_t *p = rgba_out + (dy * SQ_ICON_H + dx) * 4u;
                sq_eval_pixel(sx, sy, hdr_src, pill_src, hr, hg, hb, hold_active, p);
            }
        }
    } else if (rot_mode == Z8_SQ_OSD_ROT_CCW270) {
        for (uint32_t sy = 0u; sy < SQ_ICON_H; ++sy) {
            uint32_t dx = sy;
            for (uint32_t sx = 0u; sx < SQ_ICON_W; ++sx) {
                uint32_t dy = (SQ_ICON_W - 1u) - sx;
                uint8_t *p = rgba_out + (dy * SQ_ICON_H + dx) * 4u;
                sq_eval_pixel(sx, sy, hdr_src, pill_src, hr, hg, hb, hold_active, p);
            }
        }
    } else {
        for (uint32_t sy = 0u; sy < SQ_ICON_H; ++sy) {
            uint8_t *row_out = rgba_out + sy * (SQ_ICON_W * 4u);
            for (uint32_t sx = 0u; sx < SQ_ICON_W; ++sx) {
                sq_eval_pixel(sx, sy, hdr_src, pill_src, hr, hg, hb, hold_active, row_out + sx * 4u);
            }
        }
    }
}

void z8_sq_osd_compose_rgba(uint32_t sq_status, uint8_t *rgba_out) {
    z8_sq_osd_compose_rotated_rgba(sq_status, Z8_SQ_OSD_ROT_LAND, rgba_out);
}

/* ============================================================================
 * 5. Bare-Metal & Host-Testable Recording / Native g2+Dial / Video i-Menu Handlers
 * ============================================================================ */
static inline uint32_t rd_le32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint16_t rd_le16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, sizeof(v));
}

static uint32_t sq_active_cfg_mode(void) {
    if (!z8_sq_is_enabled()) return Z8_SQ_MODE_OFF;
    if (!sq_is_movie_mode()) return Z8_SQ_MODE_OFF;
    uint32_t m = __atomic_load_n(&z8_sq_state()->mode, __ATOMIC_ACQUIRE);
    return (m < Z8_SQ_MODE_COUNT) ? m : Z8_SQ_MODE_OFF;
}

static int sq_g1_slot_bound(uint32_t slot_idx) {
    if (slot_idx >= Z8_SQ_G1_SLOT_COUNT) return 0;
    if (!z8_sq_is_enabled()) return 0;
    uint32_t mask = __atomic_load_n(&z8_sq_state()->g1_slot_mask, __ATOMIC_ACQUIRE);
    return (mask & (1u << slot_idx)) != 0u;
}

static int sq_slow_ratio_valid(uint32_t cap_num, uint32_t cap_den,
                               uint32_t out_num, uint32_t out_den) {
    if (cap_num == 0u || cap_den == 0u) return 1;
    return (uint64_t)cap_num * (uint64_t)out_den > (uint64_t)out_num * (uint64_t)cap_den;
}

static void sq_step_mode_delta(volatile Z8SqRuntimeState *st, int32_t delta) {
    if (delta == 0) return;
    uint32_t cur = __atomic_load_n(&st->mode, __ATOMIC_ACQUIRE);
    if (cur >= Z8_SQ_MODE_COUNT) cur = Z8_SQ_MODE_OFF;
    uint32_t mask = __atomic_load_n(&st->valid_mode_mask, __ATOMIC_ACQUIRE) & Z8_SQ_MASK_ALL;
    if ((mask & 1u) == 0u) mask = Z8_SQ_MASK_ALL;

    uint32_t popcnt = 0u;
    for (uint32_t i = 0u; i < Z8_SQ_MODE_COUNT; ++i) {
        popcnt += (mask >> i) & 1u;
    }
    uint32_t steps = (delta > 0) ? (uint32_t)delta : (uint32_t)(-(int64_t)delta);
    if ((mask & (1u << cur)) != 0u) {
        steps %= popcnt;
    } else {
        steps = ((steps - 1u) % popcnt) + 1u;
    }
    uint32_t nxt = cur;
    for (uint32_t s = 0u; s < steps; ++s) {
        for (uint32_t tries = 0u; tries < Z8_SQ_MODE_COUNT; ++tries) {
            nxt = (delta > 0)
                      ? ((nxt + 1u < Z8_SQ_MODE_COUNT) ? (nxt + 1u) : 0u)
                      : ((nxt > 0u) ? (nxt - 1u) : (Z8_SQ_MODE_COUNT - 1u));
            if ((mask & (1u << nxt)) != 0u) break;
        }
    }
    __atomic_store_n(&st->mode, nxt, __ATOMIC_RELEASE);
    if (nxt == Z8_SQ_MODE_OFF) {
        __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
        __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
    }
    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_SAVE_SQ, __ATOMIC_RELEASE);
}

/* Hook 1 (0x40D09094): Muxer Open FPS Override, Session Latch & REC UI Orientation Latch */
void sq_on_muxer_open(uint8_t *mux_param, const uint8_t *enc_row, const uint8_t *mov_cfg) {
    (void)mov_cfg;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    if (!z8_nf_ctrl()->safe_bypass) {
        uint32_t pose = sq_read_native_orient();
        __atomic_store_n(&st->rec_lock_pose, pose, __ATOMIC_RELEASE);
        __atomic_store_n(&st->rec_lock_active, 1u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != EXT_SQ_CFG_MAGIC) return;

    uint32_t mode = sq_active_cfg_mode();
    if (mode == Z8_SQ_MODE_OFF) {
        __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
        __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
        return;
    }

    uint32_t cap_den = mux_param ? rd_le32(mux_param + 0x28u) : 0u;
    uint32_t cap_num = mux_param ? rd_le32(mux_param + 0x2Cu) : 0u;
    uint32_t out_num = cap_num;
    uint32_t out_den = cap_den;
    uint32_t stride = 1u;

    if (enc_row) {
        st->last_codec = (uint32_t)enc_row[0];
        st->last_w     = (uint32_t)rd_le16(enc_row + 6u);
        st->last_h     = (uint32_t)rd_le16(enc_row + 8u);
        if (!cap_num) cap_num = rd_le32(enc_row + 0x0Cu);
        if (!cap_den) cap_den = rd_le32(enc_row + 0x10u);
    }

    if (z8_sq_mode_is_slow(mode)) {
        if (!z8_sq_mode_target_fps(mode, &out_num, &out_den) ||
            !sq_slow_ratio_valid(cap_num, cap_den, out_num, out_den)) {
            __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
            __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
            return;
        }
        if (mux_param) {
            wr_le32(mux_param + 0x28u, out_den);
            wr_le32(mux_param + 0x2Cu, out_num);
        }
        stride = 1u;
    } else if (z8_sq_mode_is_fast(mode)) {
        stride = z8_sq_mode_stride(mode);
        out_num = cap_num;
        out_den = cap_den;
    }

    st->last_cap_num = cap_num;
    st->last_cap_den = cap_den;
    st->last_out_num = out_num;
    st->last_out_den = out_den;
    __atomic_store_n(&st->isp_seen, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->isp_kept, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->isp_dropped, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->active_mode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&st->active_stride, stride, __ATOMIC_RELEASE);
    __atomic_fetch_add(&st->sessions, 1u, __ATOMIC_RELAXED);
}

/* Hook 2 (0x402F72F8): Wave5 VPS (+0xB0/+0xB4) + SPS VUI (+0x1F0/+0x1F4) Dual FPS Override */
void sq_on_vui_setup(uint8_t *w5_param, const uint8_t *enc_row) {
    if (!w5_param) return;
    uint32_t mode = sq_active_cfg_mode();
    if (!z8_sq_mode_is_slow(mode)) return;

    uint32_t out_num = 0u, out_den = 0u;
    if (!z8_sq_mode_target_fps(mode, &out_num, &out_den)) return;

    uint32_t scale_shift = 0u;
    if (enc_row && rd_le32(enc_row) == 0u) {
        scale_shift = 1u;
    }
    uint32_t cap_num = enc_row ? rd_le32(enc_row + 0x0Cu)
                               : (rd_le32(w5_param + 0x1F4u) >> scale_shift);
    uint32_t cap_den = enc_row ? rd_le32(enc_row + 0x10u)
                               : rd_le32(w5_param + 0x1F0u);
    if (!sq_slow_ratio_valid(cap_num, cap_den, out_num, out_den)) return;

    uint32_t out_ts = out_num << scale_shift;
    wr_le32(w5_param + 0xB0u,  out_den);
    wr_le32(w5_param + 0xB4u,  out_ts);
    wr_le32(w5_param + 0x1F0u, out_den);
    wr_le32(w5_param + 0x1F4u, out_ts);
    __atomic_fetch_add(&z8_sq_state()->vui_patched, 1u, __ATOMIC_RELAXED);
}

/* Hook 3 (0x407269BC): Master Audio Format Hardcoded Mute (always mute when S&Q active) */
uint32_t sq_on_audio_mute(uint32_t orig_audio_fmt) {
    if (orig_audio_fmt == 0u) return 0u;
    if (sq_active_cfg_mode() == Z8_SQ_MODE_OFF) return orig_audio_fmt;
    __atomic_fetch_add(&z8_sq_state()->audio_muted, 1u, __ATOMIC_RELAXED);
    return 0u;
}

/* Hook 13 (0x40D212A4): Pipeline B (ProRes 422 HQ / ProRes RAW HQ / N-RAW) Muxer Open */
void sq_on_muxer_open_b(uint8_t *mux_param_b, const uint8_t *mov_cfg_b) {
    volatile Z8SqRuntimeState *st = z8_sq_state();
    if (!z8_nf_ctrl()->safe_bypass) {
        uint32_t pose = sq_read_native_orient();
        __atomic_store_n(&st->rec_lock_pose, pose, __ATOMIC_RELEASE);
        __atomic_store_n(&st->rec_lock_active, 1u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != EXT_SQ_CFG_MAGIC) return;

    uint32_t mode = sq_active_cfg_mode();
    if (mode == Z8_SQ_MODE_OFF) {
        __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
        __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
        return;
    }

    uint32_t cap_den = mux_param_b ? rd_le32(mux_param_b + 0x18u) : 0u;
    uint32_t cap_num = mux_param_b ? rd_le32(mux_param_b + 0x1Cu) : 0u;
    uint32_t out_num = cap_num;
    uint32_t out_den = cap_den;
    uint32_t stride = 1u;

    if (mux_param_b) {
        st->last_w = rd_le32(mux_param_b + 0x10u);
        st->last_h = rd_le32(mux_param_b + 0x14u);
    }
    st->last_codec = mov_cfg_b ? (0x10u + rd_le32(mov_cfg_b + 0x6Cu)) : 0x10u;

    if (z8_sq_mode_is_slow(mode)) {
        if (!z8_sq_mode_target_fps(mode, &out_num, &out_den) ||
            !sq_slow_ratio_valid(cap_num, cap_den, out_num, out_den)) {
            __atomic_store_n(&st->active_mode, Z8_SQ_MODE_OFF, __ATOMIC_RELEASE);
            __atomic_store_n(&st->active_stride, 1u, __ATOMIC_RELEASE);
            return;
        }
        if (mux_param_b) {
            wr_le32(mux_param_b + 0x18u, out_den);
            wr_le32(mux_param_b + 0x1Cu, out_num);
        }
        stride = 1u;
    } else if (z8_sq_mode_is_fast(mode)) {
        stride = z8_sq_mode_stride(mode);
        out_num = cap_num;
        out_den = cap_den;
    }

    st->last_cap_num = cap_num;
    st->last_cap_den = cap_den;
    st->last_out_num = out_num;
    st->last_out_den = out_den;
    __atomic_store_n(&st->isp_seen_b, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->isp_kept, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->isp_dropped, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->active_mode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&st->active_stride, stride, __ATOMIC_RELEASE);
    __atomic_fetch_add(&st->sessions, 1u, __ATOMIC_RELAXED);
}

/* Hook 14 (0x40727C0C): Pipeline B Audio Format Auto-Mute */
void sq_on_audio_mute_ptr(uint32_t *fmt_ptr) {
    if (!fmt_ptr) return;
    *fmt_ptr = sq_on_audio_mute(*fmt_ptr);
}

/* Hook 4 (0x40D08514): Pipeline A ISP -> Wave5 Frame Decimation Gate */
uint32_t sq_on_isp_frame(void) {
    if (!z8_sq_is_enabled() || !sq_is_movie_mode()) return 1u;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    uint32_t stride = __atomic_load_n(&st->active_stride, __ATOMIC_ACQUIRE);
    if (stride < 2u) return 1u;

    uint32_t idx = __atomic_fetch_add(&st->isp_seen, 1u, __ATOMIC_RELAXED);
    if ((idx % stride) == 0u) {
        __atomic_fetch_add(&st->isp_kept, 1u, __ATOMIC_RELAXED);
        return 1u;
    }
    __atomic_fetch_add(&st->isp_dropped, 1u, __ATOMIC_RELAXED);
    return 0u;
}

/* Hook 15 (0x40D201DC): Pipeline B ISP -> ProRes/N-RAW Frame Decimation Gate */
uint32_t sq_on_isp_frame_b(void) {
    if (!z8_sq_is_enabled() || !sq_is_movie_mode()) return 1u;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    uint32_t stride = __atomic_load_n(&st->active_stride, __ATOMIC_ACQUIRE);
    if (stride < 2u) return 1u;

    uint32_t idx = __atomic_fetch_add(&st->isp_seen_b, 1u, __ATOMIC_RELAXED);
    if ((idx % stride) == 0u) {
        __atomic_fetch_add(&st->isp_kept, 1u, __ATOMIC_RELAXED);
        return 1u;
    }
    __atomic_fetch_add(&st->isp_dropped, 1u, __ATOMIC_RELAXED);
    return 0u;
}

/* Hook 16 (0x406D2900) & Hook 16b (0x406D29D4): Nikon NCTG Tag 0x0016 & Tag 0x0017 FPS */
void sq_on_nctg_fps(uint8_t *nctg_fps_pair) {
    if (!nctg_fps_pair) return;
    uint32_t mode = sq_active_cfg_mode();
    if (!z8_sq_mode_is_slow(mode)) return;
    uint32_t out_num = 0u, out_den = 0u;
    if (!z8_sq_mode_target_fps(mode, &out_num, &out_den)) return;
    uint32_t cap_num = rd_le32(nctg_fps_pair + 0u);
    uint32_t cap_den = rd_le32(nctg_fps_pair + 4u);
    if (!sq_slow_ratio_valid(cap_num, cap_den, out_num, out_den)) return;
    wr_le32(nctg_fps_pair + 0u, out_num);
    wr_le32(nctg_fps_pair + 4u, out_den);
}

/* Hook 19 (0x4071AFF0): Sanitize MoviePlayCfg (0xA045FA4A0) before 0x40CF3FFC.
 * Nikon's stock Wave5/PipeB playback planners reject fps_mode 7/8/9 (Slow 30/25/24p)
 * for everything except 1080p 8-bit H.264 (codec=0, res=2, bitdepth=1), causing
 * zero-pool allocation + NULL VPU_InitWithBitcode + permanent hourglass deadlock. */
void sq_on_pb_cfg_fix(uint8_t *play_cfg) {
    if (!play_cfg) return;
    if (z8_nf_ctrl()->safe_bypass) return;

    /* 1280x720 (res=3) is rejected by Wave5Dec_SetConfig (0x402F3D4C), which only
     * accepts res in {0=8K, 1=4K, 2=1080p}. Map HEVC 30/25/24p res=3 -> 0 so both
     * Wave5Dec_SetConfig and .live_plan (0x402F3264) supply the exact 1280x720
     * FHD-30p plan (identical to 3:2 1280x852); map other codecs/fps res=3 -> 2. */
    uint32_t res_in   = rd_le32(play_cfg + 0x08u);
    uint32_t codec_in = rd_le32(play_cfg + 0x04u);
    uint32_t fps_in   = rd_le32(play_cfg + 0x0Cu);
    if (res_in == 3u) {
        wr_le32(play_cfg + 0x08u, (codec_in == 1u && fps_in >= 2u && fps_in <= 4u) ? 0u : 2u);
    }

    uint32_t fps_mode = fps_in;
    if (fps_mode < 7u || fps_mode > 9u) return;

    uint32_t codec    = codec_in; /* 0=H264, 1=H265, 2=ProRes422, 3=ProResRAW, 4=N-RAW */
    uint32_t res      = rd_le32(play_cfg + 0x08u); /* 0=8K, 1=4K, 2=1080p */
    uint32_t bitdepth = rd_le32(play_cfg + 0x18u); /* 1=8-bit, 2=10-bit, 3..5=12-bit/RAW */
    if (codec == 0u && res == 2u && bitdepth == 1u) {
        return; /* Preserve stock Nikon 1080p 8-bit H.264 slow-motion playback path */
    }

    wr_le32(play_cfg + 0x0Cu, fps_mode - 5u); /* 7->2 (30p), 8->3 (25p), 9->4 (24p) */
    play_cfg[0x28u] = 0u;                     /* Clear is_slow so 0x40CF9258 uses normal fps */
}

/* Pure resolver for Hook 22 (0x40CF9A04):
 * Nikon's static group planner (0x40CF9960 -> 0x402F3260 -> 0x42A002D4) returns
 * group=3 (IBBP [2,0,1] reorder) for 1080p 24/25/30/50/60p H.264 solely from
 * container output FPS. 120p/100p N-RAW S&Q proxies are encoded as IPPP without
 * B-frames (no 'ctts' box), so Nikon's MP4 demuxer sets 0xA0319F2A0 = 1 (instead
 * of 2 when both 'ctts' and 'stss' exist). Downgrading group 3 -> 1 for opened
 * AVC streams with ctts_stss_state < 2 fixes all four downstream consumers:
 *   - 0x40CF94A4 (reorder callback -> sequential 0,1,2 passthrough)
 *   - 0x40CF98A4 (decoder start -> Wave5 [0xA02E98508+0x738] & 0xA031B0D4C)
 *   - 0x40CFFE6C (frame feeder -> skips mod-3 B-frame index adjustment)
 *   - 0x40CF8114 (seek/scrub snapper -> aligns to k*gop + 1)
 * All clips with B-frames ('ctts' present -> state == 2, including N-RAW/
 * ProRes RAW/H.264 60->30 and stock 1080p <=60p AVC) stay strictly untouched. */
uint32_t sq_pb_group_resolve(uint32_t stock_group, uint32_t safe_bypass,
                             uint32_t play_codec, uint32_t mp4_codec,
                             uint32_t mp4_w, uint32_t mp4_h,
                             uint32_t mp4_ctts_state) {
    uint32_t g = stock_group & 0xFFu;
    if (g != 3u) return g;
    if (safe_bypass != 0u) return g;
    if (play_codec != 0u) return g;
    if (mp4_codec == 0u && mp4_w != 0u && mp4_h != 0u && mp4_ctts_state < 2u) {
        return 1u;
    }
    return g;
}

/* Hook 22 (0x40CF9A04): Playback Reorder Group Fix for Non-CTTS H.264 Proxies */
uint32_t sq_on_pb_group_fix(uint32_t stock_group) {
    return sq_pb_group_resolve(
        stock_group,
        z8_nf_ctrl()->safe_bypass,
        sq_read_pb_play_codec(),
        sq_read_pb_mp4_codec(),
        sq_read_pb_mp4_w(),
        sq_read_pb_mp4_h(),
        sq_read_pb_mp4_ctts()
    );
}

/* Hook 5 (0x402F66F4): Wave5 4-Frame Batch Flush Clean Tail-Pad */
uint32_t sq_on_w5_tail_pad(void) {
    if (!z8_sq_is_enabled() || !sq_is_movie_mode()) return 0u;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    if (__atomic_load_n(&st->active_stride, __ATOMIC_ACQUIRE) < 2u) return 0u;
    __atomic_fetch_add(&st->w5_padded, 1u, __ATOMIC_RELAXED);
    return 1u;
}

/* Hook 6 (0x41020F80): Lock-Free Native g2 Press+Dial (16 Buttons + f6) + Multi-Slot Video i-Menu
 *
 * ZERO mutexes, ZERO ROM setting reads — reads only decoded_words[] and cached atomic state!
 *   - Path A: Any Video i-menu (Page 0x5D8) tile bound via g1 -> OK (+1) & Main/Sub Dial (+/-1).
 *   - Path B: Any g2 button bound in active_bank ->
 *       * Hold button in Video LV standby: lights Nikon-yellow OSD (shows <DIAL> OFF if OFF)
 *         and lets Main/Sub Command Dial switch S&Q rates cleanly while suppressing shutter/aperture.
 *       * f6=OFF: releasing without turning dial leaves mode unchanged (pure native Nikon Press+Dial).
 *       * f6=ON: tapping bound button without turning dial arms 5s latch (f6_latch_active=1) so user
 *         can release button and turn dial one-handed; re-pressing button, shutter/OK/menu, or 5s
 *         timeout cleanly cancels latch.
 */
void sq_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words) {
    if (!raw_body || !decoded_words) return;
#if !defined(V71R7_HOST_TEST) || defined(Z8_HIL_HOST_TEST)
    z8_hil_on_key_decode(raw_body, decoded_words);
#endif
    /* Photo LiveView quick hotkey (default OFF!) & on-camera face enrollment keys */
    z8_fp_on_key_decode(raw_body, decoded_words);
#ifndef V71R7_HOST_TEST
    if (decoded_words[1] & 2u) {
        extern void filmsim_play_pressed(void);
        filmsim_play_pressed();
    }
#endif
    if (!z8_sq_is_enabled()) return;
    volatile Z8SqRuntimeState *st = z8_sq_state();

    /* --- Path A: Video Mode i-Menu (Pages 0x5D8/0x61F) Multi-Slot OK / Main+Sub Dial Control --- */
    uint32_t cur_slot = sq_read_imenu_slot();
    int on_imenu_sq = (sq_is_movie_mode() &&
                       sq_is_imenu_page_top() &&
                       sq_read_rec_state() == 0u &&
                       sq_read_imenu_mode_id() == Z8_SQ_IMENU_MODE_VIDEO &&
                       sq_g1_slot_bound(cur_slot));
    /* Accept BOTH Multi-Selector Center (0x2A -> w0 & 0x8000) AND physical OK/J (0x4A -> w1 & 0x0001) */
    uint32_t ok_down = ((raw_body[0x2Au] != 0u) ||
                        (raw_body[0x4Au] != 0u) ||
                        ((decoded_words[0] & UINT32_C(0x00008000)) != 0u) ||
                        ((decoded_words[1] & UINT32_C(0x00000001)) != 0u)) ? 1u : 0u;
    uint32_t ok_prev = st->ok_prev;
    st->ok_prev = ok_down;
    if (!ok_down) {
        st->ok_latch = 0u;
    }
    if (on_imenu_sq) {
        int32_t dial_delta = (int32_t)decoded_words[4] + (int32_t)decoded_words[5];
        if (dial_delta != 0) {
            sq_step_mode_delta(st, dial_delta);
            decoded_words[4] = 0u;
            decoded_words[5] = 0u;
            __atomic_fetch_add(&st->dial_steps, 1u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&st->imenu_hits, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&st->imenu_redraw_req, 1u, __ATOMIC_RELEASE);
        }
        if (ok_down && !ok_prev) {
            sq_step_mode_delta(st, 1);
            __atomic_fetch_add(&st->imenu_hits, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&st->imenu_redraw_req, 1u, __ATOMIC_RELEASE);
            st->ok_latch = 1u;
        }
    }
    if (st->ok_latch) {
        decoded_words[0] &= ~UINT32_C(0x00008000);
        decoded_words[1] &= ~UINT32_C(0x00000001);
    }

    /* --- Path B: Native g2 Press+Command Dial (All 16 Dial-Capable Body Buttons + f6) --- */
    uint32_t bank = __atomic_load_n(&st->active_bank, __ATOMIC_ACQUIRE) & 3u;
    uint32_t g2_mask = __atomic_load_n(&st->g2_btn_mask[bank], __ATOMIC_ACQUIRE) & 0xFFFFu;
    if (g2_mask == 0u) {
        if (st->held_btn_mask || st->f6_latch_active || st->dial_ui_active) {
            st->hotkey_prev     = 0u;
            st->hotkey_latch    = 0u;
            st->held_btn_mask   = 0u;
            st->dial_used       = 0u;
            st->f6_latch_active = 0u;
            st->f6_latch_ticks  = 0u;
            __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
        }
        return;
    }

    /* Sample which currently-bound g2 buttons are pressed in decoded_words[0..2] */
    uint32_t pressed_mask = 0u;
    for (uint32_t b = 0u; b < Z8_SQ_G2_BTN_COUNT; ++b) {
        if ((g2_mask & (1u << b)) == 0u) continue;
        if ((decoded_words[k_sq_g2_buttons[b].word_idx] & k_sq_g2_buttons[b].bit_mask) != 0u) {
            pressed_mask |= (1u << b);
        }
    }

    uint32_t prev_mask = st->hotkey_prev;
    st->hotkey_prev = pressed_mask;
    uint32_t rising = pressed_mask & ~prev_mask;
    int in_lv = sq_in_video_liveview_standby();

    /* Leaving Video LiveView standby immediately cancels f6 latch & OSD hold highlight */
    if (!in_lv) {
        st->f6_latch_active = 0u;
        st->f6_latch_ticks  = 0u;
        __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
    }

    /* Release held buttons that are no longer physically down */
    uint32_t still_held = st->held_btn_mask & pressed_mask;
    uint32_t was_held   = st->held_btn_mask;
    st->held_btn_mask   = still_held;

    /* Transition from held -> all released */
    if (was_held != 0u && still_held == 0u) {
        uint32_t f6_on = __atomic_load_n(&st->f6_on, __ATOMIC_ACQUIRE);
        if (in_lv && f6_on && !st->dial_used && !st->hotkey_latch) {
            /* f6 Release button to use dial: arm 5s one-handed dial session! */
            st->f6_latch_active = 1u;
            st->f6_latch_ticks  = Z8_SQ_F6_TIMEOUT_TICKS;
            __atomic_store_n(&st->dial_ui_active, 1u, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&st->dial_ui_active,
                             st->f6_latch_active ? 1u : 0u, __ATOMIC_RELEASE);
        }
        st->dial_used = 0u;
    }
    if (pressed_mask == 0u) {
        st->hotkey_latch = 0u;
    }

    /* Handle rising edge of any bound g2 button in Video LiveView standby */
    if (rising != 0u && in_lv) {
        if (st->f6_latch_active) {
            /* Re-pressing bound button cancels active f6 latch without re-arming */
            st->f6_latch_active = 0u;
            st->f6_latch_ticks  = 0u;
            st->hotkey_latch    = 1u;
            st->held_btn_mask  |= rising;
            st->dial_used       = 0u;
            __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
        } else {
            st->held_btn_mask |= rising;
            st->hotkey_latch   = 0u;
            st->dial_used      = 0u;
            __atomic_store_n(&st->dial_ui_active, 1u, __ATOMIC_RELEASE);
        }
    }

    /* Cancel active f6 latch if user presses another non-bound control (e.g. half-shutter, OK, MENU) */
    if (st->f6_latch_active && st->held_btn_mask == 0u && in_lv) {
        uint32_t non_bound_w0 = decoded_words[0];
        uint32_t non_bound_w1 = decoded_words[1];
        uint32_t non_bound_w2 = decoded_words[2];
        for (uint32_t b = 0u; b < Z8_SQ_G2_BTN_COUNT; ++b) {
            if ((g2_mask & (1u << b)) == 0u) continue;
            uint32_t wi = k_sq_g2_buttons[b].word_idx;
            uint32_t bm = k_sq_g2_buttons[b].bit_mask;
            if (wi == 0u) non_bound_w0 &= ~bm;
            else if (wi == 1u) non_bound_w1 &= ~bm;
            else non_bound_w2 &= ~bm;
        }
        /* Shutter/half-shutter, OK, or any other physical key cancels f6 latch cleanly */
        if ((non_bound_w0 | non_bound_w1 | non_bound_w2) != 0u) {
            st->f6_latch_active = 0u;
            st->f6_latch_ticks  = 0u;
            __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
        }
    }

    /* Suppress all currently-latched g2 buttons in decoded_words[] */
    uint32_t suppress = st->held_btn_mask;
    if (suppress != 0u) {
        for (uint32_t b = 0u; b < Z8_SQ_G2_BTN_COUNT; ++b) {
            if ((suppress & (1u << b)) == 0u) continue;
            decoded_words[k_sq_g2_buttons[b].word_idx] &= ~k_sq_g2_buttons[b].bit_mask;
        }
    }

    /* Consume Main/Sub Command Dial whenever holding bound g2 button (not cancel-press) OR f6 latched */
    int dial_session = ((st->held_btn_mask != 0u && !st->hotkey_latch) || st->f6_latch_active != 0u);
    if (dial_session && in_lv) {
        int32_t dial_delta = (int32_t)decoded_words[4] + (int32_t)decoded_words[5];
        decoded_words[4] = 0u;
        decoded_words[5] = 0u;
        if (dial_delta != 0) {
            sq_step_mode_delta(st, dial_delta);
            st->dial_used = 1u;
            if (st->f6_latch_active) {
                st->f6_latch_ticks = Z8_SQ_F6_TIMEOUT_TICKS;
            }
            __atomic_fetch_add(&st->hotkey_cycles, 1u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&st->dial_steps, 1u, __ATOMIC_RELAXED);
        }
    }
}

/* ============================================================================
 * 6. Native Video i-Menu (Page 0x5D8) & BMP & g2/g1 Text Hooks (Hooks 7..11, 17..18)
 * ============================================================================ */

/* Hook 7 (0x404D8CD4): Never grey out any Video i-menu slot bound to S&Q via g1 while idle */
uint32_t sq_imenu_override_disable(uint32_t orig_disable, uint32_t mode_id, uint32_t slot_idx) {
    if (mode_id == Z8_SQ_IMENU_MODE_VIDEO && sq_is_movie_mode() &&
        sq_read_rec_state() == 0u && sq_g1_slot_bound(slot_idx))
        return 0u;
    return orig_disable;
}

/* Hook 8 (0x404CC4C8): Override bound Video i-menu tile icon to live S&Q 88x36 grayscale PNG */
uint32_t sq_imenu_override_tile_bmp(uint32_t slot_idx) {
    if (sq_read_imenu_mode_id() != Z8_SQ_IMENU_MODE_VIDEO || !sq_is_movie_mode()) return 0u;
    if (!sq_g1_slot_bound(slot_idx)) return 0u;
    uint32_t mode = __atomic_load_n(&z8_sq_state()->mode, __ATOMIC_ACQUIRE);
    if (mode >= Z8_SQ_MODE_COUNT) mode = Z8_SQ_MODE_OFF;
    return Z8_SQ_IMENU_BMP_BASE + mode;
}

/* Hook 9 (0x404D3128): Override centered banner text when any S&Q Video i-menu tile is focused */
uint32_t sq_imenu_override_banner_text(uint32_t orig_text_id, void *banner_widget) {
    if (sq_read_imenu_mode_id() != Z8_SQ_IMENU_MODE_VIDEO || !sq_is_movie_mode() || !z8_sq_is_enabled())
        return orig_text_id;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    uintptr_t bw = (uintptr_t)banner_widget;
    if (sq_valid_ram_ptr(bw, 0x40u)) {
        __atomic_store_n(&st->imenu_banner_lo, (uint32_t)bw, __ATOMIC_RELEASE);
        __atomic_store_n(&st->imenu_banner_hi, (uint32_t)(bw >> 32u), __ATOMIC_RELEASE);
    }
    if (!sq_g1_slot_bound(sq_read_imenu_slot())) return orig_text_id;
    uint32_t mode = __atomic_load_n(&st->mode, __ATOMIC_ACQUIRE);
    if (mode >= Z8_SQ_MODE_COUNT) mode = Z8_SQ_MODE_OFF;
    return Z8_SQ_IMENU_TEXT_BASE + mode;
}

#ifndef V71R7_HOST_TEST
/* Lock-free reset of rear touchscreen pressed highlight left by 0x404CC1F8.
 * Disassembly of 0x404CC284 -> 0x403F62B4/0x403F62A8 confirms it only writes
 * [x0+0x98], [0xA032F8168]=0, [pw+0xA8]=0, [pw+0x3C]=1 with zero mutexes. */
static inline void sq_clear_touch_highlight(void) {
    uintptr_t pw = *(const volatile uintptr_t *)(uintptr_t)UINT64_C(0xA032F4EE0);
    if (!sq_valid_ram_ptr(pw, 0xB0u)) {
        pw = *(const volatile uintptr_t *)(uintptr_t)UINT64_C(0xA032F8168);
    }
    if (sq_valid_ram_ptr(pw, 0xB0u)) {
        ((void (*)(void *))(uintptr_t)UINT64_C(0x404CC284))((void *)pw);
    }
}

/* Repaint all g1-bound S&Q tiles (landscape 0xA034126D8 + portrait 0xA034132D8)
 * and the centered banner widget on Page 0x5D8 / 0x61F.
 * Called ONLY asynchronously from z8_sq_imenu_poll_redraw() on the live_ui_poll()
 * thread — never synchronously from GUI event callbacks. */
static void sq_imenu_repaint_now(volatile Z8SqRuntimeState *st) {
    if (!z8_sq_is_enabled() || !sq_is_movie_mode() || sq_read_rec_state() != 0u ||
        !sq_is_imenu_page_top() || sq_read_imenu_mode_id() != Z8_SQ_IMENU_MODE_VIDEO)
        return;

    uint32_t g1_mask = __atomic_load_n(&st->g1_slot_mask, __ATOMIC_ACQUIRE) & 0x0FFFu;
    if (g1_mask == 0u) return;

    uint32_t mode = __atomic_load_n(&st->mode, __ATOMIC_ACQUIRE);
    if (mode >= Z8_SQ_MODE_COUNT) mode = Z8_SQ_MODE_OFF;

    void *pg_mark = NULL;

    /* 1. Acquire Nikon GUI mutex (0xA032BBD68) ONLY around lock-free widget mutations (0x403F61EC). */
    ((void (*)(void *))(uintptr_t)UINT64_C(0x40D2BFB4))((void *)(uintptr_t)UINT64_C(0xA032BBD68));

    if (sq_is_imenu_page_top() && sq_read_imenu_mode_id() == Z8_SQ_IMENU_MODE_VIDEO) {
        /* 1a. Update every g1-bound S&Q tile icon on Landscape (0xA034126D8) and Portrait (0xA034132D8) */
        const uintptr_t arrays[2] = { UINT64_C(0xA034126D8), UINT64_C(0xA034132D8) };
        for (uint32_t slot = 0u; slot < Z8_SQ_G1_SLOT_COUNT; ++slot) {
            if ((g1_mask & (1u << slot)) == 0u) continue;
            for (uint32_t k = 0u; k < 2u; ++k) {
                uintptr_t entry = arrays[k] + (uintptr_t)slot * 256u;
                uintptr_t tile_w = *(const volatile uintptr_t *)(entry + 8u);
                if (sq_valid_ram_ptr(tile_w, 0x40u)) {
                    ((void (*)(void *, uint32_t, uint32_t))(uintptr_t)UINT64_C(0x403F61EC))(
                        (void *)tile_w, 1u, Z8_SQ_IMENU_BMP_BASE + mode);
                }
            }
        }
        /* 1b. Update centered banner text widget if focused slot is bound to S&Q */
        uint32_t cur_slot = sq_read_imenu_slot();
        if (cur_slot < Z8_SQ_G1_SLOT_COUNT && (g1_mask & (1u << cur_slot)) != 0u) {
            uint64_t blo = (uint64_t)__atomic_load_n(&st->imenu_banner_lo, __ATOMIC_ACQUIRE);
            uint64_t bhi = (uint64_t)__atomic_load_n(&st->imenu_banner_hi, __ATOMIC_ACQUIRE);
            uintptr_t bw = (uintptr_t)(blo | (bhi << 32u));
            if (sq_valid_ram_ptr(bw, 0x40u)) {
                uint32_t kind = *(const volatile uint32_t *)(bw + 12u);
                if (kind <= 3u) {
                    ((void (*)(void *, uint32_t, uint32_t))(uintptr_t)UINT64_C(0x403F61EC))(
                        (void *)bw, kind, Z8_SQ_IMENU_TEXT_BASE + mode);
                }
            }
        }
        void *pg = sq_current_page_ptr();
        if (sq_valid_ram_ptr((uintptr_t)pg, 0x60u)) {
            pg_mark = (uint8_t *)pg + 0x18u;
        }
    }

    /* 2. Release GUI mutex BEFORE calling ROM_MARK & ROM_REDRAW */
    ((void (*)(void *))(uintptr_t)UINT64_C(0x40D2BF60))((void *)(uintptr_t)UINT64_C(0xA032BBD68));

    if (pg_mark) {
        ((void (*)(void *, uintptr_t))(uintptr_t)UINT64_C(0x4039E848))(
            pg_mark, UINT64_C(0x403EFE48));
        ((void (*)(uintptr_t, uint32_t, uint32_t))(uintptr_t)UINT64_C(0x403EFED8))(
            UINT64_C(0x403EFE74), 3u, 7u);
    }
}
#endif

/* Hook 23 (0x4048B2BC): Video i-Menu State 0 OK / Rear Touchscreen Tap Activate.
 * Runs on the GUI thread when the user taps an S&Q tile on the rear touchscreen
 * (0x4048BAA4 -> 0x4048BDAC -> 0x4048BE0C(0, 0x1c)) or triggers virtual OK.
 * Returns 1 if handled/swallowed (skipping stock 0x4048A6C8(0xE0) freeze), 0 for stock. */
uint32_t sq_imenu_on_activate(void) {
    if (!z8_sq_is_enabled() || !sq_is_movie_mode()) return 0u;
    if (!sq_is_imenu_page_top()) return 0u;
    if (sq_read_imenu_mode_id() != Z8_SQ_IMENU_MODE_VIDEO) return 0u;
    uint32_t cur_slot = sq_read_imenu_slot();
    if (!sq_g1_slot_bound(cur_slot)) return 0u;

    /* Recording guard: never mutate mode/active_stride or invoke
     * z8_sq_sync_native_state() during active recording. Return 1u (fail-closed
     * no-op swallow) on a bound S&Q tile so stock 0x4048B2BC cannot fall through
     * into 0x4048A6C8(0xE0) even if cached disable bit 8 was still 0. */
    if (sq_read_rec_state() != 0u) {
#ifndef V71R7_HOST_TEST
        sq_clear_touch_highlight();
#endif
        return 1u;
    }

    /* Safe on GUI thread while idle: refresh valid_mode_mask & self-heal g1 mask. */
    z8_sq_sync_native_state();
    if (!z8_sq_is_enabled() || !sq_g1_slot_bound(cur_slot)) return 0u;

    volatile Z8SqRuntimeState *st = z8_sq_state();
    sq_step_mode_delta(st, 1);
    __atomic_fetch_add(&st->imenu_hits, 1u, __ATOMIC_RELAXED);

#ifndef V71R7_HOST_TEST
    /* Clear pressed highlight lock-free; defer GUI mutex + tile/banner repaint
     * to z8_sq_imenu_poll_redraw() to avoid GUI-thread mutex re-entrancy. */
    sq_clear_touch_highlight();
#endif
    __atomic_store_n(&st->imenu_redraw_req, 1u, __ATOMIC_RELEASE);
    return 1u;
}

/* Hooks 10 & 11 (0x4032DC80 / 0x4032DD60): Serve 14 grayscale PNGs (0x8100..0x810B + 0x810C/0x810D 72x36) */
const uint8_t *sq_bmp_lookup(uint32_t bmp_id, uint32_t *size_out) {
    if (bmp_id < Z8_SQ_IMENU_BMP_BASE ||
        bmp_id >= Z8_SQ_IMENU_BMP_BASE + Z8_SQ_IMENU_BMP_COUNT)
        return NULL;
    uint32_t idx = bmp_id - Z8_SQ_IMENU_BMP_BASE;
    if (size_out) *size_out = k_sq_imenu_png_sizes[idx];
    return k_sq_imenu_png_ptrs[idx];
}

/* Hook 17 (0x4053C728): Native g2 Page 0x1F6 bottom focus label ("Slow & Quick (S&Q)") */
uint32_t sq_g2_override_focus_text(uint32_t orig_text_id, uint32_t btn_row_idx) {
    if (!z8_sq_is_enabled()) return orig_text_id;
    int g2_bit = z8_sq_g2_find_by_row(btn_row_idx);
    if (g2_bit < 0) return orig_text_id;
    const volatile Z8SqRuntimeState *st = z8_sq_state();
    uint32_t bank = __atomic_load_n(&st->active_bank, __ATOMIC_ACQUIRE) & 3u;
    uint32_t mask = __atomic_load_n(&st->g2_btn_mask[bank], __ATOMIC_ACQUIRE);
    if ((mask & (1u << (uint32_t)g2_bit)) != 0u) return Z8_SQ_TITLE_TEXT_ID;
    return orig_text_id;
}

/* Hook 18 (0x40523ED8): Native g1 Page 0x1F4 bottom focus banner (strictly Video g1 0x1F4 only!) */
uint32_t sq_g1_override_banner_text(uint32_t orig_text_id, void *page) {
    if (!sq_valid_ram_ptr((uintptr_t)page, 0x20u)) return orig_text_id;
    uint16_t page_id = *(const volatile uint16_t *)((const uint8_t *)page + 2u);
    if (page_id != Z8_SQ_G1_GRID_PAGE) return orig_text_id; /* Photo f1 (0x1CF) untouched! */
    int16_t slot = sq_read_g1_slot();
    if (slot < 0 || slot >= (int16_t)Z8_SQ_G1_SLOT_COUNT) return orig_text_id;
    if (sq_g1_slot_bound((uint32_t)slot)) return Z8_SQ_TITLE_TEXT_ID;
    return orig_text_id;
}

/* Called periodically from live_ui_poll():
 *   1. Decays f6 release-to-use-dial timeout (5s) lock-free.
 *   2. Periodically (~150 ms) syncs active Custom Settings Bank, f6, and g2/g1 NVRAM self-heal.
 *   3. Immediately repaints bound Video i-menu tiles + centered banner on Page 0x5D8. */
void z8_sq_imenu_poll_redraw(void) {
    volatile Z8SqRuntimeState *st = z8_sq_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != EXT_SQ_CFG_MAGIC) return;

#ifdef V71R7_HOST_TEST
    if (__atomic_load_n(&st->f6_latch_active, __ATOMIC_ACQUIRE)) {
        uint32_t ticks = __atomic_load_n(&st->f6_latch_ticks, __ATOMIC_ACQUIRE);
        if (ticks > 1u) {
            __atomic_store_n(&st->f6_latch_ticks, ticks - 1u, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&st->f6_latch_ticks, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&st->f6_latch_active, 0u, __ATOMIC_RELEASE);
            if (__atomic_load_n(&st->held_btn_mask, __ATOMIC_ACQUIRE) == 0u) {
                __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
            }
        }
    }
    (void)__atomic_exchange_n(&st->imenu_redraw_req, 0u, __ATOMIC_ACQ_REL);
#else
    uint64_t now = sq_now_us();
    uint64_t last = st->g_sync_last_us;
    if (last == 0u || (now >= last && (now - last) >= UINT64_C(50000))) {
        /* 50 ms cadence for f6 timeout decay (100 ticks = 5.0 s) */
        if (__atomic_load_n(&st->f6_latch_active, __ATOMIC_ACQUIRE)) {
            uint32_t ticks = __atomic_load_n(&st->f6_latch_ticks, __ATOMIC_ACQUIRE);
            if (ticks > 1u) {
                __atomic_store_n(&st->f6_latch_ticks, ticks - 1u, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&st->f6_latch_ticks, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&st->f6_latch_active, 0u, __ATOMIC_RELEASE);
                if (__atomic_load_n(&st->held_btn_mask, __ATOMIC_ACQUIRE) == 0u) {
                    __atomic_store_n(&st->dial_ui_active, 0u, __ATOMIC_RELEASE);
                }
            }
        }
        /* Sync bank / f6 / NVRAM self-heal every ~150 ms when idle (not recording/quiesced) */
        if (last == 0u || (now >= last && (now - last) >= UINT64_C(150000))) {
            st->g_sync_last_us = now;
            if (!sq_quiesced() && sq_read_rec_state() == 0u) {
                z8_sq_sync_native_state();
                z8_fp_f2_sync_native_state();
            }
        }
    }

    if (!__atomic_exchange_n(&st->imenu_redraw_req, 0u, __ATOMIC_ACQ_REL)) return;
    sq_imenu_repaint_now(st);
#endif
}

/* ============================================================================
 * 7. REC Active Screen UI Orientation Lock (Hook 12: 0x4038D510)
 * ============================================================================ */
uint32_t sq_on_ui_pose_update_block(void) {
    if (z8_nf_ctrl()->safe_bypass) return 0u;
    volatile Z8SqRuntimeState *st = z8_sq_state();
    if (!sq_is_movie_mode() || sq_read_rec_state() == 0u) {
        if (__atomic_load_n(&st->rec_lock_active, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&st->rec_lock_active, 0u, __ATOMIC_RELEASE);
        }
        return 0u;
    }
    if (!__atomic_load_n(&st->rec_lock_active, __ATOMIC_ACQUIRE)) {
        uint32_t pose = sq_read_native_orient();
        __atomic_store_n(&st->rec_lock_pose, pose, __ATOMIC_RELEASE);
        __atomic_store_n(&st->rec_lock_active, 1u, __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(&st->rec_orient_blocked, 1u, __ATOMIC_RELAXED);
    return 1u;
}

/* C3.11 MOVS plans memory before MP4 open, when neither GOP nor ctts is
 * available. Normal play waits for two complete GOPs (0x40CFE354), but the
 * 28 Mbps ring can run out before the second 60-frame IP GOP fits. Use
 * the stock FHD 50/60p ring size for the matching 24/25/30p AVC plans.
 * This also reserves extra space for ordinary AVC playback in those modes.
 * Keep the stock clock, reorder plan, and all other pools unchanged. */
uint32_t sq_pb_ring_bytes(const uint32_t plan[4], uint32_t stock_bytes) {
    if (stock_bytes != 10500096u || z8_nf_ctrl()->safe_bypass)
        return stock_bytes;
    if (plan[0] == 0u && plan[1] == 0u && plan[2] == 2u &&
        plan[3] >= 4u && plan[3] <= 6u)
        return 21000192u;
    return stock_bytes;
}
