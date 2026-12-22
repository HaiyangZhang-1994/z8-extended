/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C 3.11 Pure-EL1 Hands-Free USB HIL Engine:
 *   - Virtual Key / Shutter / Dial Injection (KeyMgr 50 Hz pusher + 0x41020F80 hook,
 *     MC-N10 hardware S1/S2 shutter edge driver, <= 15 s hardware timer watchdog,
 *     and instant physical MENU/Play abort)
 *   - High-Speed USB 3.2 0x95E4 Bulk Card Stager (tiered 64 KiB..2 MiB SPSC ring,
 *     D-cache clean before DMA write, full readback IEEE CRC32 verify & atomic rename,
 *     FWEXT\ default non-root staging path, FACEGAL2.BIN hot-reload trigger,
 *     and strong z8_c2_req_reload_epoch() hook for .BIN/.REQ live reload)
 *   - Live z8-extended AI AF / Face Priority / CVT1 / Trace / Live Photo controls
 *   - Native Firmware Update Sequencer (0x297 -> 0x2E0 -> 0x2E1 OK-J -> cold reboot,
 *     auto-detects both stock C 3.11 44-row Setup Menu and 45-row extended Setup Menu)
 *   - 9 USB-Connected UI & Recording Unblock Gates (Page 0x2E0 Update, Playback, Video Rec)
 *
 * Compiles cleanly for bare-metal AArch64 EL1 (-mgeneral-regs-only -mstrict-align -Oz)
 * and for host ASan+UBSan (-DZ8_USB_DEBUG_HOST_TEST).
 */
#include "z8_hil_ctrl.h"
#include "z8_nf_shared.h"
#include "z8_nf_ptp.h"
#ifdef Z8_USB_DEBUG_HOST_TEST
#include <string.h>
#else
#include "ext_menu.h"
#include "z8_ai_ui_abi.h"
#include "z8_face_vault.h"
#include "z8_enroll_hud_card.h"
#include "fp_f2_ui.h"
#include "z8_faceprio_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_subject_policy_abi.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_af_b1_abi.h"
#include "z8_l2_ring_trace_abi.h"
#include "z8_allinone_probe.h"
#include "z8_cv_thresh_abi.h"
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int   memcmp(const void *a, const void *b, size_t n);
#endif

#ifndef Z8_L0_DISP_STATE_VA
#define Z8_L0_DISP_STATE_VA        UINT64_C(0x0A02E718F8)
#endif
#ifndef Z8_L0_LAYER0_ENABLED_VA
#define Z8_L0_LAYER0_ENABLED_VA    UINT64_C(0x0A02E70EE0)
#endif
#ifndef Z8_DRAM_L4_AF_IN_FOCUS_VA
#define Z8_DRAM_L4_AF_IN_FOCUS_VA  UINT64_C(0x0A037DBED0)
#endif

#define HIL_CTX_MAGIC UINT32_C(0x43464C48) /* 'HLFC' */

typedef struct Z8HilFileCtx {
    uint32_t magic;
    int32_t  fd;
    void    *self_raw;
    void    *ring_raw;
    uint8_t *ring;         /* 64-byte aligned SPSC ring (power-of-2 ring_size) */
    uint32_t ring_size;    /* 2 MiB / 1 MiB / 512 KiB / 256 KiB / 64 KiB */
    uint32_t ring_mask;
    uint32_t stream_crc;
    char     tmp_path[64];
    char     dst_path[64];
#ifdef Z8_USB_DEBUG_HOST_TEST
    uint8_t *host_cap_buf;
    uint32_t host_cap_max;
#endif
    uint8_t  io_buf[Z8_HIL_BOUNCE_BYTES] __attribute__((aligned(64)));
    uint8_t  dir_buf[0x280]              __attribute__((aligned(64)));
} Z8HilFileCtx;

/* ============================================================================
 * 1. Platform Bindings (Bare-Metal EL1 vs Host ASan+UBSan)
 * ============================================================================ */
#ifdef Z8_USB_DEBUG_HOST_TEST
#include <stdlib.h>

static Z8HilCtrlState g_hil_host_state;
static Z8HilHostEnv  *g_hil_host_env = NULL;
static uint32_t       g_hil_host_ring_cap = Z8_HIL_RING_MAX_BYTES;
static uint32_t       g_hil_host_s1_state = 0u, g_hil_host_s2_state = 0u;
static uint32_t       g_hil_host_s1_edges = 0u, g_hil_host_s2_edges = 0u;

void z8_hil_host_set_ring_cap(uint32_t max_ring_bytes) {
    g_hil_host_ring_cap = max_ring_bytes ? max_ring_bytes : Z8_HIL_RING_MAX_BYTES;
}

void z8_hil_host_set_env(Z8HilHostEnv *env) {
    g_hil_host_env = env;
    g_hil_host_s1_state = 0u;
    g_hil_host_s2_state = 0u;
    g_hil_host_s1_edges = 0u;
    g_hil_host_s2_edges = 0u;
}

uint32_t z8_hil_host_shutter_s1_state(void) { return g_hil_host_s1_state; }
uint32_t z8_hil_host_shutter_s2_state(void) { return g_hil_host_s2_state; }
uint32_t z8_hil_host_shutter_s1_edges(void) { return g_hil_host_s1_edges; }
uint32_t z8_hil_host_shutter_s2_edges(void) { return g_hil_host_s2_edges; }

volatile Z8HilCtrlState *z8_hil_state(void) {
    return &g_hil_host_state;
}

static inline uint64_t hil_now_us(void) {
    return g_hil_host_env ? g_hil_host_env->now_us : UINT64_C(1000000);
}

static inline uint32_t hil_read_build_id(void) {
    return g_hil_host_env ? g_hil_host_env->build_id : UINT32_C(0x01031200);
}

static inline int hil_quiesced(void) {
    return (g_hil_host_env && g_hil_host_env->usb_quiesced) ? 1 : 0;
}

static inline void *hil_heap_alloc(uint32_t bytes) {
    return calloc(1u, bytes);
}

static inline void hil_heap_free(void *p) {
    free(p);
}

static void hil_read_menu_state(uint32_t *page_out, uint16_t *sel_out, uint16_t *cnt_out) {
    if (g_hil_host_env) {
        *page_out = g_hil_host_env->menu_page_id;
        *sel_out  = g_hil_host_env->menu_raw_sel;
        *cnt_out  = g_hil_host_env->menu_row_cnt;
    } else {
        *page_out = 0u;
        *sel_out  = 0u;
        *cnt_out  = 0u;
    }
}

static uint32_t hil_in_liveview(void) {
    return g_hil_host_env ? (g_hil_host_env->in_liveview ? 1u : 0u) : 1u;
}

static uint32_t hil_af_in_focus(void) {
    return g_hil_host_env ? (g_hil_host_env->af_in_focus ? 1u : 0u) : 0u;
}

static uint32_t hil_fw_check_battery(void) {
    return g_hil_host_env ? (g_hil_host_env->battery_ok ? 1u : 0u) : 1u;
}

static void hil_fw_propriety_check(uint16_t *cnt_out, uint16_t *type_out) {
    if (g_hil_host_env) {
        *cnt_out  = g_hil_host_env->fw_check_count;
        *type_out = g_hil_host_env->fw_check_type;
    } else {
        *cnt_out  = 1u;
        *type_out = Z8_HIL_FW_SLOT_MAIN_Z8;
    }
}

static void hil_keymgr_get(uint32_t words[11]) {
    if (g_hil_host_env) {
        memcpy(words, g_hil_host_env->keymgr_words, 44u);
    } else {
        memset(words, 0, 44u);
        words[0] = UINT32_C(0x00000200);
    }
}

static void hil_keymgr_post(const uint32_t words[11]) {
    if (g_hil_host_env) {
        memcpy(g_hil_host_env->keymgr_words, words, 44u);
        g_hil_host_env->keymgr_post_count += 1u;
    }
}

static void hil_shutter_s1(uint32_t down) {
    g_hil_host_s1_state = down ? 1u : 0u;
    g_hil_host_s1_edges += 1u;
}

static void hil_shutter_s2(uint32_t down) {
    g_hil_host_s2_state = down ? 1u : 0u;
    g_hil_host_s2_edges += 1u;
}

static inline void hil_feed_fp_key_hook(uint32_t *buf) { (void)buf; }

#else /* Bare-metal Nikon Z8 C 3.11 EL1 */

#define HIL_FN(a, t) ((t)(uintptr_t)UINT64_C(a))
#define HIL_ROM_CARD_OPEN       HIL_FN(0x402dd4f8, int32_t  (*)(const char *, uint32_t, uint32_t))
#define HIL_ROM_CARD_CLOSE      HIL_FN(0x402dd558, uint32_t (*)(int32_t))
#define HIL_ROM_CARD_READ       HIL_FN(0x402dd6c8, uint32_t (*)(int32_t, void *, uint32_t, uint32_t *))
#define HIL_ROM_CARD_WRITE      HIL_FN(0x402dd78c, uint32_t (*)(int32_t, const void *, uint32_t, uint32_t *, void *))
#define HIL_ROM_CARD_RENAME     HIL_FN(0x402dd9fc, uint32_t (*)(const char *, const char *))
#define HIL_ROM_CARD_REMOVE     HIL_FN(0x402dda4c, uint32_t (*)(const char *))
#define HIL_ROM_DIR_OPEN        HIL_FN(0x402ddc6c, uint32_t (*)(const char *, int32_t *))
#define HIL_ROM_DIR_NEXT        HIL_FN(0x402ddd1c, uint32_t (*)(int32_t, void *))
#define HIL_ROM_DIR_CLOSE       HIL_FN(0x402ddd6c, uint32_t (*)(int32_t))
#define HIL_ROM_HEAP_ALLOC      HIL_FN(0x40d2c408, void *(*)(uint32_t, uint32_t))
#define HIL_ROM_HEAP_FREE       HIL_FN(0x40d2c448, void (*)(void *))
#define HIL_ROM_KEY_POST        HIL_FN(0x40d271e4, void (*)(const void *))
#define HIL_ROM_KEY_GET         HIL_FN(0x40d27274, void (*)(void *))
#define HIL_ROM_SHUTTER_S1      HIL_FN(0x40fb87fc, void (*)(uint32_t))
#define HIL_ROM_SHUTTER_S2      HIL_FN(0x40fb88c8, void (*)(uint32_t))
#define HIL_ROM_FW_SCAN         HIL_FN(0x410227b8, uint32_t (*)(uint32_t, void *))
#define HIL_ROM_FW_SELECT       HIL_FN(0x410227d0, void (*)(uint32_t))
#define HIL_ROM_FW_PROPCHK      HIL_FN(0x410227e0, void (*)(void *))
#define HIL_ROM_FW_CHECK_BAT    HIL_FN(0x410229e8, uint32_t (*)(void))
#define HIL_ROM_SET_CAM_SETTING HIL_FN(0x40856bcc, void (*)(uint32_t, uint32_t))

volatile Z8HilCtrlState *z8_hil_state(void) {
    return (volatile Z8HilCtrlState *)(uintptr_t)Z8_HIL_CTRL_VA;
}

static inline uint64_t hil_now_us(void) {
    uint64_t t, f;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
    if (!f) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}

static inline uint32_t hil_read_build_id(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x401fe060);
}

static inline int hil_quiesced(void) {
    return __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_NF_STANDBY_QUIESCE_VA,
                           __ATOMIC_ACQUIRE) != 0u;
}

static inline void *hil_heap_alloc(uint32_t bytes) {
    return HIL_ROM_HEAP_ALLOC(bytes, 0u);
}

static inline void hil_heap_free(void *p) {
    if (p) HIL_ROM_HEAP_FREE(p);
}

static inline void hil_dmb_ishst(void) {
    __asm__ volatile("dmb ishst" ::: "memory");
}

static inline void hil_dcache_clean(const void *buf, uint32_t n) {
    uintptr_t p = (uintptr_t)buf & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)buf + n;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" : : : "memory");
}

static inline void hil_dcache_civac(const void *buf, uint32_t n) {
    uintptr_t p = (uintptr_t)buf & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)buf + n;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" : : : "memory");
}

static inline int hil_valid_ram(uint64_t a, uint32_t sz) {
    return a >= UINT64_C(0xA00000000) && a <= UINT64_C(0xA40000000) - (uint64_t)sz && !(a & 3ULL);
}

static inline int hil_valid_any(uint64_t a, uint32_t sz) {
    if (hil_valid_ram(a, sz)) return 1;
    return a >= UINT64_C(0x40000000) && a <= UINT64_C(0x50000000) - (uint64_t)sz && !(a & 3ULL);
}

static void hil_read_menu_state(uint32_t *page_out, uint16_t *sel_out, uint16_t *cnt_out) {
    *page_out = 0u;
    *sel_out  = 0u;
    *cnt_out  = 0u;
    uint64_t stack = *(const volatile uint64_t *)(uintptr_t)UINT64_C(0xA032B5160);
    if (!hil_valid_ram(stack, 24u)) return;
    uint32_t stride = *(const volatile uint32_t *)(uintptr_t)(stack + 0u);
    uint32_t scnt   = *(const volatile uint32_t *)(uintptr_t)(stack + 8u);
    uint64_t data   = *(const volatile uint64_t *)(uintptr_t)(stack + 16u);
    if (stride < 8u || stride > 256u || scnt < 1u || scnt > 64u ||
        !hil_valid_ram(data, scnt * stride)) {
        return;
    }
    uint64_t page = *(const volatile uint64_t *)(uintptr_t)(data + (uint64_t)(scnt - 1u) * (uint64_t)stride);
    if (!hil_valid_ram(page, 96u)) return;
    uint32_t identity = *(const volatile uint32_t *)(uintptr_t)page;
    uint16_t s0 = *(const volatile uint16_t *)(uintptr_t)(page + 50u);
    uint16_t s1 = *(const volatile uint16_t *)(uintptr_t)(page + 88u);
    *page_out = identity >> 16u;
    *sel_out  = (uint16_t)(s0 + s1);
    uint64_t desc = *(const volatile uint64_t *)(uintptr_t)(page + 80u);
    if (hil_valid_any(desc, 64u)) {
        *cnt_out = *(const volatile uint16_t *)(uintptr_t)(desc + 32u);
    }
}

static uint32_t hil_in_liveview(void) {
    uint32_t disp = *(const volatile uint32_t *)(uintptr_t)Z8_L0_DISP_STATE_VA;
    uint32_t l0en = *(const volatile uint32_t *)(uintptr_t)Z8_L0_LAYER0_ENABLED_VA;
    return (disp == 3u && l0en != 0u) ? 1u : 0u;
}

static uint32_t hil_af_in_focus(void) {
    return (*(const volatile uint8_t *)(uintptr_t)Z8_DRAM_L4_AF_IN_FOCUS_VA != 0u) ? 1u : 0u;
}

static uint32_t hil_fw_check_battery(void) {
    return (HIL_ROM_FW_CHECK_BAT() == 0u) ? 1u : 0u;
}

static void hil_fw_propriety_check(uint16_t *cnt_out, uint16_t *type_out) {
    uint8_t scan_out[164];
    memset(scan_out, 0, sizeof(scan_out));
    *cnt_out  = 0u;
    *type_out = 0u;
    if ((HIL_ROM_FW_SCAN(0u, scan_out) & 1u) == 0u) {
        return;
    }
    uint32_t valid_slots = 0u;
    for (uint32_t s = 0u; s < 20u; ++s) {
        if (scan_out[10u + s * 8u] != 0u) {
            valid_slots += 1u;
        }
    }
    if (valid_slots != 1u || scan_out[10u + Z8_HIL_FW_SLOT_MAIN_Z8 * 8u] == 0u) {
        *cnt_out  = (uint16_t)valid_slots;
        *type_out = 0u;
        return;
    }
    HIL_ROM_FW_SELECT(Z8_HIL_FW_SLOT_MAIN_Z8);
    uint32_t out_words[48];
    memset(out_words, 0, sizeof(out_words));
    HIL_ROM_FW_PROPCHK(out_words);
    *cnt_out  = (uint16_t)(out_words[0] & 0xFFFFu);
    *type_out = (uint16_t)(out_words[1] & 0xFFFFu);
}

static void hil_keymgr_get(uint32_t words[11]) {
    HIL_ROM_KEY_GET(words);
}

static void hil_keymgr_post(const uint32_t words[11]) {
    HIL_ROM_KEY_POST(words);
}

static void hil_shutter_s1(uint32_t down) { HIL_ROM_SHUTTER_S1(down ? 1u : 0u); }
static void hil_shutter_s2(uint32_t down) { HIL_ROM_SHUTTER_S2(down ? 1u : 0u); }

static inline volatile Z8AiUiState *hil_ai_ui(void) { return z8_ai_ui_state(); }
static inline volatile z8_faceprio_state_t *hil_fp(void) {
    return (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}
static inline volatile z8_subject_policy_state_t *hil_pol(void) {
    return (volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA;
}
static inline volatile Z8AfB1State *hil_b1(void) {
    return (volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
}
static inline volatile z8_l2_ring_trace_t *hil_l2t(void) {
    return (volatile z8_l2_ring_trace_t *)(uintptr_t)Z8_L2_TRACE_VA;
}
static inline volatile z8_aft1_ring_t *hil_aft1_buf(void) {
    return (volatile z8_aft1_ring_t *)(uintptr_t)Z8_IPU_SNAP_SLOT13_TAIL_VA;
}
static inline int hil_slot13_unused(void) {
    uintptr_t loaded_va = (uintptr_t)(Z8_IPU_PCNNP_STATUS_TBL_VA +
                                      (uint64_t)Z8_IPU_PCNNP770_INDEX * 20ULL + 16ULL);
    return (*(const volatile uint32_t *)loaded_va == 0u) ? 1 : 0;
}

extern void z8_fp_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words);
extern int  z8_p0_grid_is_active(void);
extern int  z8_p0_direct_is_active(void);

__attribute__((section(".hil_lab.text.fp_key"), noinline))
static int hil_f2_vkey_match(uint32_t w0, uint32_t w1, uint32_t w2) {
    uint32_t f2m = z8_fp_f2_active_mask();
    if (f2m == 0u) return 0;
    const uint32_t w[3] = { w0, w1, w2 };
    for (uint32_t b = 0u; b < Z8_FP_F2_BTN_COUNT; ++b) {
        if ((f2m & (UINT32_C(1) << b)) == 0u) continue;
        const Z8FpF2BtnInfo *bi = z8_fp_f2_btn_info(b);
        if (bi && (w[bi->word_idx] & bi->bit_mask) != 0u) return 1;
    }
    return 0;
}

__attribute__((section(".hil_lab.text.fp_key"), noinline))
static void hil_feed_fp_key_hook(uint32_t *buf) {
    const volatile Z8AiUiState *u = (const volatile Z8AiUiState *)(uintptr_t)Z8_AI_UI_STATE_VA;
    const volatile Z8FaceVaultCtrl *vc = (const volatile Z8FaceVaultCtrl *)(uintptr_t)Z8_FACE_VAULT_CTRL_VA;
    const volatile Z8EnrollSharedBlock *sh = (const volatile Z8EnrollSharedBlock *)(uintptr_t)Z8_ENROLL_SHARED_VA;
    int ui_ok   = (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC);
    int enr_act = (ui_ok && __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE) != Z8_ENROLL_IDLE);
    int ins_act = (__atomic_load_n(&vc->magic, __ATOMIC_ACQUIRE) == Z8_FACE_VAULT_CTRL_MAGIC &&
                   __atomic_load_n(&vc->insp_active, __ATOMIC_ACQUIRE) != 0u);
    int grd_act = z8_p0_grid_is_active();
    int dir_act = z8_p0_direct_is_active();
    int pb_act  = (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC &&
                   __atomic_load_n(&sh->pb_stage, __ATOMIC_ACQUIRE) != 0u);
    int hk_act  = (ui_ok && z8_fp_f2_active_mask() != 0u &&
                   (u->hotkey_prev_down != 0u || u->hotkey_state != 0u ||
                    hil_f2_vkey_match(buf[0], buf[1], buf[2])));
    if (enr_act || ins_act || grd_act || dir_act || pb_act || hk_act) {
        uint8_t zraw[96];
        memset(zraw, 0, sizeof(zraw));
        z8_fp_on_key_decode(zraw, buf);
    }
}

#endif /* !Z8_USB_DEBUG_HOST_TEST */

/* ============================================================================
 * 2. Helpers, CRC32 & SPSC File Context Management
 * ============================================================================ */
static int hil_ascii_ieq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        uint8_t ca = (uint8_t)*a++;
        uint8_t cb = (uint8_t)*b++;
        if (ca >= (uint8_t)'a' && ca <= (uint8_t)'z') ca = (uint8_t)(ca - 0x20u);
        if (cb >= (uint8_t)'a' && cb <= (uint8_t)'z') cb = (uint8_t)(cb - 0x20u);
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static int hil_is_facegal_name(const char *fname) {
    if (!fname) return 0;
    return (hil_ascii_ieq(fname, "FACEGAL2.BIN") || hil_ascii_ieq(fname, "FACEGAL.BIN")) ? 1 : 0;
}

static inline uint16_t hil_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static inline int16_t hil_rds16(const uint8_t *p) {
    return (int16_t)hil_rd16(p);
}

static inline uint32_t hil_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static inline void hil_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8u);
}

static inline void hil_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8u);
    p[2] = (uint8_t)(v >> 16u);
    p[3] = (uint8_t)(v >> 24u);
}

static uint32_t hil_crc32_step(uint32_t crc_acc, const uint8_t *p, uint32_t n) {
    uint32_t c = ~crc_acc;
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xedb88320));
        }
    }
    return ~c;
}

static int hil_ring_alloc_tiered(Z8HilFileCtx *ctx, uint32_t want_bytes) {
    if (want_bytes == 0u) return 1;
#ifdef Z8_USB_DEBUG_HOST_TEST
    if (want_bytes > g_hil_host_ring_cap) want_bytes = g_hil_host_ring_cap;
#endif
    static const uint32_t k_tiers[5] = {
        2097152u, 1048576u, 524288u, 262144u, 65536u
    };
    for (uint32_t i = 0u; i < 5u; ++i) {
        uint32_t sz = k_tiers[i];
        if (sz > want_bytes && i + 1u < 5u) continue;
        void *rraw = hil_heap_alloc(sz + 64u);
        if (rraw) {
            ctx->ring_raw  = rraw;
            ctx->ring      = (uint8_t *)(((uintptr_t)rraw + 63u) & ~(uintptr_t)63u);
            ctx->ring_size = sz;
            ctx->ring_mask = sz - 1u;
            return 1;
        }
    }
    return 0;
}

static Z8HilFileCtx *hil_file_ctx_get(volatile Z8HilCtrlState *st, int create, uint32_t ring_want) {
    uint64_t va = __atomic_load_n(&st->file_ctx_va, __ATOMIC_ACQUIRE);
    if (va != 0ULL) {
        Z8HilFileCtx *ctx = (Z8HilFileCtx *)(uintptr_t)va;
        if (ctx->magic == HIL_CTX_MAGIC) return ctx;
    }
    if (!create) return NULL;
    void *raw = hil_heap_alloc((uint32_t)(sizeof(Z8HilFileCtx) + 64u));
    if (!raw) return NULL;
    uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
    Z8HilFileCtx *ctx = (Z8HilFileCtx *)aligned;
    memset(ctx, 0, sizeof(*ctx));
    ctx->self_raw = raw;
    ctx->fd = -1;
    if (ring_want != 0u && !hil_ring_alloc_tiered(ctx, ring_want)) {
        hil_heap_free(raw);
        return NULL;
    }
    ctx->magic = HIL_CTX_MAGIC;
    __atomic_store_n(&st->file_ctx_va, (uint64_t)(uintptr_t)ctx, __ATOMIC_RELEASE);
    return ctx;
}

static void hil_file_ctx_release(volatile Z8HilCtrlState *st) {
    uint64_t va = __atomic_load_n(&st->file_ctx_va, __ATOMIC_ACQUIRE);
    if (va != 0ULL) {
        Z8HilFileCtx *ctx = (Z8HilFileCtx *)(uintptr_t)va;
        __atomic_store_n(&st->file_ctx_va, 0ULL, __ATOMIC_RELEASE);
#ifndef Z8_USB_DEBUG_HOST_TEST
        if (ctx->magic == HIL_CTX_MAGIC && ctx->fd >= 0 && (uint32_t)ctx->fd != 0x7fff0000u) {
            (void)HIL_ROM_CARD_CLOSE(ctx->fd);
            ctx->fd = -1;
        }
#else
        if (ctx->magic == HIL_CTX_MAGIC && ctx->host_cap_buf) {
            hil_heap_free(ctx->host_cap_buf);
            ctx->host_cap_buf = NULL;
            ctx->host_cap_max = 0u;
        }
#endif
        if (ctx->magic == HIL_CTX_MAGIC) {
            void *rraw = ctx->ring_raw;
            void *sraw = ctx->self_raw;
            ctx->ring = NULL;
            ctx->ring_raw = NULL;
            ctx->ring_size = 0u;
            ctx->ring_mask = 0u;
            ctx->magic = 0u;
            if (rraw) hil_heap_free(rraw);
            hil_heap_free(sraw);
        }
    }
}

static volatile Z8HilCtrlState *hil_ensure_init(void) {
    volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) {
        volatile uint32_t *w = (volatile uint32_t *)st;
        for (uint32_t i = 0u; i < sizeof(Z8HilCtrlState) / 4u; ++i) w[i] = 0u;
        st->version = Z8_HIL_CTRL_VERSION;
        __atomic_store_n(&st->magic, Z8_HIL_CTRL_MAGIC, __ATOMIC_RELEASE);
    }
    return st;
}

static int hil_playback_active(void);

static void hil_sync_shutter_edges(uint32_t prev_w0, uint32_t next_w0) {
    uint32_t p1 = (prev_w0 & UINT32_C(0x80000000)) != 0u;
    uint32_t p2 = (prev_w0 & UINT32_C(0x40000000)) != 0u;
    uint32_t n1 = (next_w0 & UINT32_C(0x80000000)) != 0u;
    uint32_t n2 = (next_w0 & UINT32_C(0x40000000)) != 0u;
    if (p1 == n1 && p2 == n2) return;
    /* Release order: S2(0) before S1(0) — always allowed even on SAFE.FLAG/quiesce. */
    if (p2 && !n2) hil_shutter_s2(0u);
    if (p1 && !n1) hil_shutter_s1(0u);
    if (z8_nf_is_safe_bypass() || hil_quiesced()) return;
    /* Press order: S1(1) before S2(1) — matches Nikon MC-N10 0x9457 (0x407e244c). */
    if (!p1 && n1) hil_shutter_s1(1u);
    if (!p2 && n2) {
#ifndef Z8_USB_DEBUG_HOST_TEST
        extern void live_press_notify(void);
        live_press_notify();
#endif
        hil_shutter_s2(1u);
    }
}

/* Hands-free Playback helper: rising PLAY boots PbRuntime if dormant; rising REC
 * in Playback dispatches directly to PbRuntime.nb_request and consumes the REC bit. */
static int hil_sync_pb_vkeys(uint32_t prev_w1, uint32_t next_w1) {
#ifndef Z8_USB_DEBUG_HOST_TEST
    if (z8_nf_is_safe_bypass() || hil_quiesced()) return 0;
    uintptr_t reg_va = __atomic_load_n((const volatile uintptr_t *)(uintptr_t)Z8_NF_REGISTRY_ROOT_VA, __ATOMIC_ACQUIRE);
    if ((reg_va & 7u) != 0u || reg_va < UINT64_C(0xa00000000) || reg_va > UINT64_C(0xa40000000) - 64u) return 0;
    const volatile uint32_t *rh = (const volatile uint32_t *)reg_va;
    if (rh[0] != UINT32_C(0x47525846)) return 0; /* 'FXRG' */
    if (!(prev_w1 & UINT32_C(0x00000002)) && (next_w1 & UINT32_C(0x00000002))) {
        if (__atomic_load_n((const volatile uintptr_t *)(reg_va + 16u), __ATOMIC_ACQUIRE) == 0u) {
            uintptr_t fn = __atomic_load_n((const volatile uintptr_t *)(reg_va + 56u), __ATOMIC_ACQUIRE);
            if ((fn & 3u) == 0u && fn >= UINT64_C(0x40196000) && fn < UINT64_C(0x401a0000)) {
                ((void (*)(void))fn)();
            }
        }
    }
    if (!(prev_w1 & UINT32_C(0x00002000)) && (next_w1 & UINT32_C(0x00002000)) && hil_playback_active()) {
        uintptr_t pb_va = __atomic_load_n((const volatile uintptr_t *)(reg_va + 16u), __ATOMIC_ACQUIRE);
        if ((pb_va & 7u) == 0u && pb_va >= UINT64_C(0xa00000000) && pb_va <= UINT64_C(0xa40000000) - 9848u) {
            volatile uint32_t *pb = (volatile uint32_t *)pb_va;
            if (pb[0] == UINT32_C(0x50425549) && pb[1] == 9848u &&
                __atomic_load_n(&pb[56u / 4u], __ATOMIC_ACQUIRE) != 0u &&
                __atomic_load_n(&pb[9356u / 4u], __ATOMIC_ACQUIRE) == 0u) {
                __atomic_store_n(&pb[9352u / 4u], 1u, __ATOMIC_RELEASE);
                return 1;
            }
        }
    }
#else
    (void)prev_w1;
    (void)next_w1;
#endif
    return 0;
}

static void hil_release_pushed_vkey(volatile Z8HilCtrlState *st) {
    if (st->vkey_pushed_flag == 0u) return;
    uint32_t prev_w0 = st->vkey_pushed_w0;
    uint32_t buf[11];
    memset(buf, 0, sizeof(buf));
    hil_keymgr_get(buf);
    buf[0] &= ~prev_w0;
    buf[1] &= ~st->vkey_pushed_w1;
    buf[2] &= ~st->vkey_pushed_w2;
    buf[4] = 0u;
    buf[5] = 0u;
    buf[6] = 0u;
    buf[7] = 0u;
    st->vkey_pushed_w0   = 0u;
    st->vkey_pushed_w1   = 0u;
    st->vkey_pushed_w2   = 0u;
    st->vkey_pushed_flag = 0u;
    hil_feed_fp_key_hook(buf);
    hil_keymgr_post(buf);
    hil_sync_shutter_edges(prev_w0, 0u);
}

void z8_hil_reset_dormant(void) {
    volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z8_HIL_CTRL_MAGIC) {
        __atomic_store_n(&st->file_reset, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&st->file_producer, __ATOMIC_ACQUIRE)) return;
        hil_release_pushed_vkey(st);
        hil_file_ctx_release(st);
    }
    volatile uint32_t *w = (volatile uint32_t *)st;
    for (uint32_t i = 0u; i < sizeof(Z8HilCtrlState) / 4u; ++i) w[i] = 0u;
}

/* ============================================================================
 * 3. Lock-Free Virtual Key & Shutter Engine (KeyMgr + Hook 0x41020F80)
 * ============================================================================ */
static void hil_arm_virtual_key(volatile Z8HilCtrlState *st, uint32_t w0, uint32_t w1,
                                uint32_t w2, int16_t d_main, int16_t d_sub, uint32_t dur_ms) {
    if (dur_ms == 0u || (w0 == 0u && w1 == 0u && w2 == 0u && d_main == 0 && d_sub == 0)) {
        __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
        st->vkey_w0 = 0u;
        st->vkey_w1 = 0u;
        st->vkey_w2 = 0u;
        __atomic_store_n(&st->vkey_req_gen, st->vkey_req_gen + 1u, __ATOMIC_RELEASE);
        return;
    }
    if (dur_ms > Z8_HIL_MAX_HOLD_MS) dur_ms = Z8_HIL_MAX_HOLD_MS;
    __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
    st->vkey_w0 = w0;
    st->vkey_w1 = w1;
    st->vkey_w2 = w2;
    st->vkey_expire_us = hil_now_us() + (uint64_t)dur_ms * UINT64_C(1000);
    if (d_main != 0 || d_sub != 0) {
        st->vkey_dial_main = d_main;
        st->vkey_dial_sub  = d_sub;
        __atomic_store_n(&st->vkey_dial_gen, st->vkey_dial_gen + 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&st->vkey_active, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&st->vkey_req_gen, st->vkey_req_gen + 1u, __ATOMIC_RELEASE);
}

static void hil_vkey_worker_tick(volatile Z8HilCtrlState *st) {
    uint32_t active = __atomic_load_n(&st->vkey_active, __ATOMIC_ACQUIRE);
    uint32_t rgen   = __atomic_load_n(&st->vkey_req_gen, __ATOMIC_ACQUIRE);
    uint64_t now    = hil_now_us();

    if (active && now >= st->vkey_expire_us) {
        __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
        st->vkey_w0 = 0u;
        st->vkey_w1 = 0u;
        st->vkey_w2 = 0u;
        st->vkey_auto_releases += 1u;
        active = 0u;
    }

    if (!active) {
        if (st->vkey_pushed_flag != 0u || rgen != st->vkey_ack_gen) {
            hil_release_pushed_vkey(st);
            __atomic_store_n(&st->vkey_ack_gen, rgen, __ATOMIC_RELEASE);
        }
        return;
    }

    uint32_t dgen = __atomic_load_n(&st->vkey_dial_gen, __ATOMIC_ACQUIRE);
    int need_dial = (dgen != st->vkey_dial_ack);
    uint32_t nw0 = st->vkey_w0;
    uint32_t nw1 = st->vkey_w1;
    uint32_t nw2 = st->vkey_w2;

    if (rgen != st->vkey_ack_gen || st->vkey_pushed_flag == 0u || need_dial ||
        st->vkey_pushed_w0 != nw0 || st->vkey_pushed_w1 != nw1 || st->vkey_pushed_w2 != nw2) {
        uint32_t buf[11];
        memset(buf, 0, sizeof(buf));
        hil_keymgr_get(buf);
        buf[0] &= ~st->vkey_pushed_w0;
        buf[1] &= ~st->vkey_pushed_w1;
        buf[2] &= ~st->vkey_pushed_w2;
        buf[4] = 0u;
        buf[5] = 0u;
        buf[6] = 0u;
        buf[7] = 0u;
        /* Physical MENU (w1 bit 15) or Play (w1 bit 1) aborts all virtual holds */
        if ((buf[1] & UINT32_C(0x00008002)) != 0u) {
            uint32_t prev_w0 = st->vkey_pushed_w0;
            __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
            st->vkey_w0 = 0u;
            st->vkey_w1 = 0u;
            st->vkey_w2 = 0u;
            st->vkey_pushed_w0   = 0u;
            st->vkey_pushed_w1   = 0u;
            st->vkey_pushed_w2   = 0u;
            st->vkey_pushed_flag = 0u;
            hil_sync_shutter_edges(prev_w0, 0u);
            if (st->seq_state == Z8_HIL_SEQ_ST_RUNNING) {
                __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ABORTED, __ATOMIC_RELEASE);
                st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            }
            st->vkey_manual_aborts += 1u;
            __atomic_store_n(&st->vkey_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }
        buf[0] |= nw0;
        buf[1] |= nw1;
        buf[2] |= nw2;
        if (need_dial) {
            buf[4] = (uint32_t)(int32_t)st->vkey_dial_main;
            buf[5] = (uint32_t)(int32_t)st->vkey_dial_sub;
            __atomic_store_n(&st->vkey_dial_ack, dgen, __ATOMIC_RELEASE);
        }
        uint32_t prev_w0 = st->vkey_pushed_w0;
        uint32_t prev_w1 = st->vkey_pushed_w1;
        int consumed_rec = hil_sync_pb_vkeys(prev_w1, nw1);
        if (consumed_rec) {
            buf[1] &= ~UINT32_C(0x00002000);
        }
        st->vkey_pushed_w0   = nw0;
        st->vkey_pushed_w1   = consumed_rec ? (nw1 & ~UINT32_C(0x00002000)) : nw1;
        st->vkey_pushed_w2   = nw2;
        st->vkey_pushed_flag = 1u;
        hil_feed_fp_key_hook(buf);
        hil_keymgr_post(buf);
        hil_sync_shutter_edges(prev_w0, nw0);
        st->vkey_inject_frames += 1u;
        __atomic_store_n(&st->vkey_ack_gen, rgen, __ATOMIC_RELEASE);
    }
}

void z8_hil_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words) {
    if (!raw_body || !decoded_words) return;
    volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) return;
    if (z8_nf_is_safe_bypass()) return;

    uint32_t phys_abort = decoded_words[1] & UINT32_C(0x00008002);
    uint32_t active = __atomic_load_n(&st->vkey_active, __ATOMIC_ACQUIRE);
    if (phys_abort != 0u) {
        if (active || st->vkey_pushed_flag != 0u || st->seq_state == Z8_HIL_SEQ_ST_RUNNING) {
            __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
            st->vkey_w0 = 0u;
            st->vkey_w1 = 0u;
            st->vkey_w2 = 0u;
            if ((st->vkey_pushed_w0 & UINT32_C(0xC0000000)) == 0u) {
                st->vkey_pushed_w0   = 0u;
                st->vkey_pushed_w1   = 0u;
                st->vkey_pushed_w2   = 0u;
                st->vkey_pushed_flag = 0u;
            }
            if (st->seq_state == Z8_HIL_SEQ_ST_RUNNING) {
                __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ABORTED, __ATOMIC_RELEASE);
                st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            }
            st->vkey_manual_aborts += 1u;
        }
        return;
    }

    if (!active) return;

    uint64_t now = hil_now_us();
    if (now >= st->vkey_expire_us) {
        __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
        st->vkey_w0 = 0u;
        st->vkey_w1 = 0u;
        st->vkey_w2 = 0u;
        if ((st->vkey_pushed_w0 & UINT32_C(0xC0000000)) == 0u) {
            st->vkey_pushed_w0   = 0u;
            st->vkey_pushed_w1   = 0u;
            st->vkey_pushed_w2   = 0u;
            st->vkey_pushed_flag = 0u;
        }
        st->vkey_auto_releases += 1u;
        return;
    }

    decoded_words[0] |= st->vkey_w0;
    decoded_words[1] |= st->vkey_w1;
    decoded_words[2] |= st->vkey_w2;

    uint32_t dgen = __atomic_load_n(&st->vkey_dial_gen, __ATOMIC_ACQUIRE);
    if (dgen != st->vkey_dial_ack) {
        decoded_words[4] = (uint32_t)((int32_t)decoded_words[4] + (int32_t)st->vkey_dial_main);
        decoded_words[5] = (uint32_t)((int32_t)decoded_words[5] + (int32_t)st->vkey_dial_sub);
        __atomic_store_n(&st->vkey_dial_ack, dgen, __ATOMIC_RELEASE);
    }
    st->vkey_inject_frames += 1u;
}

/* ============================================================================
 * 4. CPU2 Non-Blocking Auto-Menu & Native Firmware Update Sequencer
 * ============================================================================ */
#define HIL_KEY_W0_S1    UINT32_C(0x80000000)
#define HIL_KEY_W0_OK    UINT32_C(0x00008000)
#define HIL_KEY_W0_RIGHT UINT32_C(0x00000080)
#define HIL_KEY_W0_LEFT  UINT32_C(0x00000040)
#define HIL_KEY_W0_UP    UINT32_C(0x00000020)
#define HIL_KEY_W0_DOWN  UINT32_C(0x00000010)
#define HIL_KEY_W1_OK_J  UINT32_C(0x00000001)
#define HIL_KEY_W1_PLAY  UINT32_C(0x00000002)
#define HIL_KEY_W1_MENU  UINT32_C(0x00008000)

static void hil_seq_pulse(volatile Z8HilCtrlState *st, uint32_t w0, uint32_t w1,
                          uint32_t hold_ms, uint32_t post_gap_ms) {
    hil_arm_virtual_key(st, w0, w1, 0u, 0, 0, hold_ms);
    st->seq_step_count += 1u;
    st->seq_next_step_us = hil_now_us() + (uint64_t)(hold_ms + post_gap_ms) * UINT64_C(1000);
}

static uint32_t hil_dir_toward(uint16_t cur, uint16_t cnt, uint16_t target) {
    if (cur == target || cnt == 0u) return HIL_KEY_W0_OK;
    return (cur < target) ? HIL_KEY_W0_DOWN : HIL_KEY_W0_UP;
}

static inline int usb_unblock_mtp_active(void);

static int hil_storage_reserved(void) {
    return usb_unblock_mtp_active();
}

static int hil_playback_active(void) {
#ifdef Z8_USB_DEBUG_HOST_TEST
    return g_hil_host_env && !g_hil_host_env->in_liveview && g_hil_host_env->menu_page_id == 0u;
#else
    uint64_t p = *(const volatile uint64_t *)(uintptr_t)UINT64_C(0xa032280c8);
    return !(p & 7u) && hil_valid_ram(p, 0x58u) &&
           *(const volatile uint32_t *)(uintptr_t)(p + 0x54u) == 2u;
#endif
}

static void hil_seq_finish(volatile Z8HilCtrlState *st, uint32_t err) {
    st->seq_err = err;
    st->seq_active_cmd = Z8_HIL_SEQ_NONE;
    __atomic_store_n(&st->seq_state, err ? Z8_HIL_SEQ_ST_ERROR : Z8_HIL_SEQ_ST_DONE, __ATOMIC_RELEASE);
}

static void hil_seq_worker_tick(volatile Z8HilCtrlState *st) {
    uint32_t rgen = __atomic_load_n(&st->seq_req_gen, __ATOMIC_ACQUIRE);
    if (rgen != st->seq_ack_gen) {
        uint32_t cmd = st->seq_req_cmd;
        hil_arm_virtual_key(st, 0u, 0u, 0u, 0, 0, 0u);
        if (cmd == Z8_HIL_SEQ_NONE) {
            st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_IDLE, __ATOMIC_RELEASE);
            __atomic_store_n(&st->seq_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }
        st->seq_active_cmd   = cmd;
        st->seq_err          = Z8_HIL_ERR_NONE;
        st->seq_step_count   = 0u;
        st->seq_subphase     = 0u;
        st->seq_next_step_us = (cmd >= Z8_HIL_SEQ_PLAY_IDLE) ? hil_now_us() + 1500000ULL : 0ULL;
        __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_RUNNING, __ATOMIC_RELEASE);
        __atomic_store_n(&st->seq_ack_gen, rgen, __ATOMIC_RELEASE);
    }

    if (st->seq_state != Z8_HIL_SEQ_ST_RUNNING) return;
    uint64_t now = hil_now_us();
    if (now < st->seq_next_step_us) return;

    uint32_t page = 0u;
    uint16_t sel = 0u, cnt = 0u;
    hil_read_menu_state(&page, &sel, &cnt);
    st->last_menu_page = page;
    st->last_menu_sel  = sel;
    st->last_menu_cnt  = cnt;

    if (st->seq_active_cmd == Z8_HIL_SEQ_PLAY_IDLE) {
        if (!st->seq_step_count) {
            if (!hil_in_liveview() || (page && page != 0x5d7u) || hil_playback_active()) {
                hil_seq_finish(st, Z8_HIL_ERR_SEQ_TIMEOUT);
                return;
            }
            hil_seq_pulse(st, 0u, HIL_KEY_W1_PLAY, 160u, 440u);
        } else if (hil_playback_active()) {
            hil_seq_finish(st, 0u);
        } else if (++st->seq_step_count >= 12u) {
            hil_seq_finish(st, Z8_HIL_ERR_SEQ_TIMEOUT);
        } else {
            st->seq_next_step_us = now + 200000ULL;
        }
        return;
    }

    if (st->seq_active_cmd == Z8_HIL_SEQ_GOTO_LIVEVIEW) {
        if ((page == 0u || page == 0x5D7u) && hil_in_liveview()) {
            hil_seq_finish(st, 0u);
            return;
        }
        if (st->seq_step_count >= 10u) {
            hil_seq_finish(st, Z8_HIL_ERR_SEQ_TIMEOUT);
            return;
        }
        hil_seq_pulse(st, HIL_KEY_W0_S1, 0u, 220u, 380u);
        return;
    }

    if (st->seq_active_cmd == Z8_HIL_SEQ_FW_UPDATE ||
        st->seq_active_cmd == Z8_HIL_SEQ_FW_PREVIEW ||
        st->seq_active_cmd == Z8_HIL_SEQ_FW_IDLE) {
        int preview = (st->seq_active_cmd == Z8_HIL_SEQ_FW_PREVIEW);
        if (st->seq_active_cmd >= Z8_HIL_SEQ_FW_PREVIEW) {
            if (!st->seq_subphase && (!hil_in_liveview() || (page && page != 0x5d7u))) {
                hil_seq_finish(st, Z8_HIL_ERR_FW_PRECHECK);
                return;
            }
            if ((page == 0x2e1u || page == 0x2e8u) && (preview || st->seq_subphase != 2u || cnt != 2u)) {
                hil_seq_finish(st, Z8_HIL_ERR_FW_PRECHECK);
                return;
            }
            if (preview && page == 0x2e0u) {
                if (cnt == 4u && sel == 0u && st->seq_subphase == 1u) {
                    st->seq_subphase = 3u;
                    hil_seq_pulse(st, HIL_KEY_W0_DOWN, 0u, 220u, 380u);
                    return;
                }
                hil_seq_finish(st, (cnt == 4u && sel == 1u) ? 0u : Z8_HIL_ERR_NO_UPDATE_ROW);
                return;
            }
            if (page && page != 0x5d7u && page != 1u && page != 0x297u &&
                page != 0x2e0u && page != 0x2e1u && page != 0x2e8u) {
                hil_seq_finish(st, Z8_HIL_ERR_FW_PRECHECK);
                return;
            }
        }
        if (preview) st->seq_subphase = 1u;
        if (st->seq_subphase == 0u) {
            uint32_t bat = hil_fw_check_battery();
            uint16_t fcnt = 0u, ftype = 0u;
            hil_fw_propriety_check(&fcnt, &ftype);
            st->fw_battery_ok  = bat;
            st->fw_check_count = fcnt;
            st->fw_check_type  = ftype;
            if (!bat) {
                hil_seq_finish(st, Z8_HIL_ERR_LOW_BATTERY);
                return;
            }
            if (fcnt != 1u || (ftype != Z8_HIL_FW_SLOT_MAIN_Z8 && ftype != 1u)) {
                hil_seq_finish(st, Z8_HIL_ERR_FW_PRECHECK);
                return;
            }
            st->seq_step_count = 0u;
            st->seq_subphase   = 1u;
        }

        if (st->seq_step_count >= 40u) {
            hil_seq_finish(st, Z8_HIL_ERR_SEQ_TIMEOUT);
            return;
        }

        if (page == 0u || page == 0x5D7u) {
            hil_seq_pulse(st, 0u, HIL_KEY_W1_MENU, 280u, 520u);
        } else if (page == 1u) {
            if (sel == 4u) {
                hil_seq_pulse(st, HIL_KEY_W0_RIGHT, 0u, 240u, 420u);
            } else {
                hil_seq_pulse(st, hil_dir_toward(sel, cnt, 4u), 0u, 220u, 360u);
            }
        } else if (page == 0x297u) {
            /* Stock Z8 C 3.11 Setup Menu (cnt=44): row 42 = Firmware version (0x2E0), row 43 = 0x4F1.
             * Extended Setup Menu (cnt=45):        row 43 = Firmware version (0x2E0), row 44 = 0x4F1. */
            uint16_t ver_row = (cnt == 45u) ? 43u : ((cnt == 44u) ? 42u : (uint16_t)(cnt - 1u));
            if (cnt > 0u && sel == ver_row) {
                hil_seq_pulse(st, HIL_KEY_W0_OK, 0u, 280u, 550u);
            } else if (cnt > 0u) {
                uint16_t down_d = (sel <= ver_row) ? (uint16_t)(ver_row - sel)
                                                   : (uint16_t)(cnt - sel + ver_row);
                uint16_t up_d = (uint16_t)(cnt - down_d);
                hil_seq_pulse(st, (up_d < down_d) ? HIL_KEY_W0_UP : HIL_KEY_W0_DOWN,
                              0u, 220u, 360u);
            } else {
                hil_seq_pulse(st, HIL_KEY_W0_UP, 0u, 220u, 380u);
            }
        } else if (page == 0x2E0u && cnt == 4u) {
            if (sel == 0u && st->seq_subphase == 1u) {
                hil_seq_pulse(st, HIL_KEY_W0_DOWN, 0u, 220u, 380u);
            } else if (sel == 1u && st->seq_subphase == 1u) {
                st->seq_subphase = 2u;
                hil_seq_pulse(st, HIL_KEY_W0_OK, 0u, 280u, 600u);
            } else {
                hil_seq_finish(st, Z8_HIL_ERR_NO_UPDATE_ROW);
            }
        } else if (page == 0x2E6u && cnt == 2u) {
            if (sel == 1u) {
                st->seq_subphase = 2u;
                hil_seq_pulse(st, HIL_KEY_W0_OK, 0u, 280u, 600u);
            } else {
                hil_seq_pulse(st, hil_dir_toward(sel, cnt, 1u), 0u, 220u, 380u);
            }
        } else if (page == 0x2E1u || page == 0x2E8u) {
            if (cnt != 2u || st->seq_subphase != 2u || hil_storage_reserved() ||
                z8_hil_file_busy() || st->file_ctx_va) {
                hil_seq_finish(st, Z8_HIL_ERR_FW_PRECHECK);
                return;
            }
            if (sel != 0u) {
                hil_seq_pulse(st, HIL_KEY_W0_UP, 0u, 220u, 380u);
            } else {
                /* Page 0x2E1 requires OK-J (w1=0x1, ev=0x2ae); legacy 0x2E8 uses OK (w0=0x8000). */
                st->seq_active_cmd = Z8_HIL_SEQ_NONE;
                __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_DONE, __ATOMIC_RELEASE);
                if (page == 0x2E1u) {
                    hil_seq_pulse(st, 0u, HIL_KEY_W1_OK_J, 320u, 800u);
                } else {
                    hil_seq_pulse(st, HIL_KEY_W0_OK, 0u, 320u, 800u);
                }
            }
        } else {
            hil_seq_pulse(st, HIL_KEY_W0_LEFT, 0u, 240u, 420u);
        }
    }
}

/* ============================================================================
 * 5. CPU2 Streaming Card File Stager, CRC32 Verifier & Stale FW Cleaner
 * ============================================================================ */
static int hil_sanitize_rel_name(const uint8_t *src, uint32_t max_len, char out[39]) {
    memset(out, 0, 39u);
    if (!src) return 0;
    uint32_t n = 0u;
    for (; n < max_len && n < 38u && src[n] != 0u; ++n) {
        uint8_t c = src[n];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            if (c >= 'a' && c <= 'z') c = (uint8_t)(c - ('a' - 'A'));
            out[n] = (char)c;
        } else {
            return 0;
        }
    }
    if (n == 0u || out[0] == '.') return 0;
    out[n] = '\0';
    return 1;
}

static void hil_build_card_path(char out[64], char drv, int on_root, const char *name) {
    out[0] = (drv == 'B') ? 'B' : 'A';
    out[1] = ':';
    out[2] = '\\';
    uint32_t at = 3u;
    if (!on_root) {
        static const char k_fwx[7] = "FWEXT\\";
        for (uint32_t i = 0u; i < 6u; ++i) out[at++] = k_fwx[i];
    }
    while (name && *name && at < 63u) {
        out[at++] = *name++;
    }
    out[at] = '\0';
}

#ifndef Z8_USB_DEBUG_HOST_TEST
static int hil_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a++ != *b++) return 0;
    }
    return *a == *b;
}

static int hil_extract_dir_name_upper(const uint8_t *entry, char out[40]) {
    int lfn = (entry[0x0eu] || entry[0x0fu]);
    uint32_t lim = lfn ? 38u : 13u, n = 0u;
    for (; n < lim; ++n) {
        unsigned c = lfn ? ((unsigned)entry[14u + 2u * n] | ((unsigned)entry[15u + 2u * n] << 8u))
                         : (unsigned)entry[n];
        if (!c) break;
        if (c > 127u) return 0;
        if (c >= 'a' && c <= 'z') c -= ('a' - 'A');
        out[n] = (char)c;
    }
    out[n] = '\0';
    return (n > 0u) ? 1 : 0;
}

static int hil_is_z8_fw_bin_name(const char *s) {
    uint32_t len = 0u;
    while (s[len]) len++;
    if (len != 12u) return 0;
    for (unsigned i = 4u; i < 8u; ++i) {
        if ((unsigned)(s[i] - '0') > 9u) return 0;
    }
    if (s[0] != 'Z' || s[1] != '_' || s[2] != '8' || s[3] != '_') return 0;
    if (s[8] != '.' || s[9] != 'B' || s[10] != 'I' || s[11] != 'N') return 0;
    return 1;
}

static void hil_remove_stale_fw_on_drive(Z8HilFileCtx *ctx, char drv, const char *keep_upper) {
    char root[4];
    root[0] = (drv == 'B') ? 'B' : 'A';
    root[1] = ':';
    root[2] = '\\';
    root[3] = '\0';
    int32_t dfd = -1;
    if (HIL_ROM_DIR_OPEN(root, &dfd) == 0u && dfd >= 0) {
        char to_rm[8][40];
        uint32_t rm_cnt = 0u;
        for (uint32_t guard = 0u; guard < 512u && rm_cnt < 8u; ++guard) {
            if (hil_quiesced()) break;
            memset(ctx->dir_buf, 0, sizeof(ctx->dir_buf));
            if (HIL_ROM_DIR_NEXT(dfd, ctx->dir_buf) != 0u) break;
            char nm[40];
            if (!hil_extract_dir_name_upper(ctx->dir_buf, nm)) continue;
            if (!hil_is_z8_fw_bin_name(nm)) continue;
            if (keep_upper && hil_streq(nm, keep_upper)) continue;
            memcpy(to_rm[rm_cnt++], nm, 40u);
        }
        (void)HIL_ROM_DIR_CLOSE(dfd);
        for (uint32_t i = 0u; i < rm_cnt; ++i) {
            char full[64];
            hil_build_card_path(full, drv, 1, to_rm[i]);
            (void)HIL_ROM_CARD_REMOVE(full);
        }
    }
    char tmp1[64], tmp2[64];
    hil_build_card_path(tmp1, drv, 1, "HILSTAGE.TMP");
    hil_build_card_path(tmp2, drv, 0, "HILSTAGE.TMP");
    if (!keep_upper || !hil_streq(keep_upper, "HILSTAGE.TMP")) {
        (void)HIL_ROM_CARD_REMOVE(tmp1);
        (void)HIL_ROM_CARD_REMOVE(tmp2);
    }
}

static int hil_verify_file_stream(volatile Z8HilCtrlState *st, Z8HilFileCtx *ctx,
                                  const char *path, uint32_t exp_bytes, uint32_t exp_crc32) {
    int32_t fd = HIL_ROM_CARD_OPEN(path, 0u, 0x20u);
    if (fd < 0 || (uint32_t)fd == 0x7fff0000u) {
        st->file_err = Z8_HIL_ERR_CARD_OPEN;
        return 0;
    }
    uint8_t *rbuf = (ctx->ring && ctx->ring_size >= Z8_HIL_BOUNCE_BYTES) ? ctx->ring : ctx->io_buf;
    uint32_t rcap = (rbuf == ctx->ring) ? ctx->ring_size : (uint32_t)sizeof(ctx->io_buf);
    if (rcap > Z8_HIL_CARD_IO_CHUNK) rcap = Z8_HIL_CARD_IO_CHUNK;

    uint32_t total = 0u;
    uint32_t crc = 0u;
    int ok = 1;
    while (total < exp_bytes) {
        if (hil_quiesced()) { ok = 0; st->file_err = Z8_HIL_ERR_CARD_READ; break; }
        uint32_t want = exp_bytes - total;
        if (want > rcap) want = rcap;
        uint32_t got = 0u;
        hil_dcache_civac(rbuf, want);
        uint32_t rc = HIL_ROM_CARD_READ(fd, rbuf, want, &got);
        if (rc != 0u || got == 0u) {
            ok = 0;
            st->file_err = (rc != 0u) ? Z8_HIL_ERR_CARD_READ : Z8_HIL_ERR_SIZE_MISMATCH;
            break;
        }
        crc = hil_crc32_step(crc, rbuf, got);
        total += got;
        __atomic_store_n(&st->file_bytes_done, total, __ATOMIC_RELEASE);
    }
    if (ok) {
        uint32_t extra = 0u;
        hil_dcache_civac(ctx->io_buf, 16u);
        if (HIL_ROM_CARD_READ(fd, ctx->io_buf, 16u, &extra) == 0u && extra != 0u) {
            ok = 0;
            st->file_err = Z8_HIL_ERR_SIZE_MISMATCH;
        }
    }
    (void)HIL_ROM_CARD_CLOSE(fd);
    st->file_actual_crc32 = crc;
    if (ok && total != exp_bytes) {
        st->file_err = Z8_HIL_ERR_SIZE_MISMATCH;
        return 0;
    }
    if (ok && crc != exp_crc32) {
        st->file_err = Z8_HIL_ERR_CRC_MISMATCH;
        return 0;
    }
    return ok;
}

static int hil_drain_ring_to_fd(volatile Z8HilCtrlState *st, Z8HilFileCtx *ctx, uint32_t max_drain) {
    if (!ctx->ring || ctx->ring_size == 0u) {
        st->file_err = Z8_HIL_ERR_CARD_WRITE;
        return 0;
    }
    uint32_t wr = __atomic_load_n(&st->file_ring_wr, __ATOMIC_ACQUIRE);
    uint32_t rd = st->file_ring_rd;
    uint32_t avail = wr - rd;
    if (avail == 0u) return 1;
    if (avail > max_drain) avail = max_drain;

    uint32_t pos = 0u;
    while (pos < avail) {
        if (hil_quiesced()) {
            st->file_err = Z8_HIL_ERR_CARD_WRITE;
            return 0;
        }
        uint32_t idx = (rd + pos) & ctx->ring_mask;
        uint32_t contig = ctx->ring_size - idx;
        uint32_t take = avail - pos;
        if (take > contig) take = contig;
        const void *wptr;
        if ((idx & 63u) == 0u) {
            if (take > Z8_HIL_CARD_IO_CHUNK) take = Z8_HIL_CARD_IO_CHUNK;
            wptr = ctx->ring + idx;
        } else {
            if (take > (uint32_t)sizeof(ctx->io_buf)) take = (uint32_t)sizeof(ctx->io_buf);
            memcpy(ctx->io_buf, ctx->ring + idx, take);
            wptr = ctx->io_buf;
        }
        ctx->stream_crc = hil_crc32_step(ctx->stream_crc, (const uint8_t *)wptr, take);
        /* Clean D-cache lines before stock card DMA write */
        hil_dcache_clean(wptr, take);
        uint32_t done = 0u;
        uint32_t rc = HIL_ROM_CARD_WRITE(ctx->fd, wptr, take, &done, NULL);
        if (rc != 0u || done != take) {
            st->file_err = Z8_HIL_ERR_CARD_WRITE;
            return 0;
        }
        pos += take;
        uint32_t new_rd = rd + pos;
        __atomic_store_n(&st->file_ring_rd, new_rd, __ATOMIC_RELEASE);
        __atomic_store_n(&st->file_bytes_done, new_rd, __ATOMIC_RELEASE);
    }
    return 1;
}
#else /* Z8_USB_DEBUG_HOST_TEST */
static void hil_host_drain_ring(volatile Z8HilCtrlState *st, Z8HilFileCtx *ctx) {
    if (!ctx || !ctx->ring || ctx->ring_size == 0u) return;
    uint32_t wr = __atomic_load_n(&st->file_ring_wr, __ATOMIC_ACQUIRE);
    uint32_t rd = st->file_ring_rd;
    uint32_t avail = wr - rd;
    uint32_t pos = 0u;
    while (pos < avail) {
        uint32_t idx = (rd + pos) & ctx->ring_mask;
        uint32_t take = ctx->ring_size - idx;
        if (take > avail - pos) take = avail - pos;
        ctx->stream_crc = hil_crc32_step(ctx->stream_crc, ctx->ring + idx, take);
        if (ctx->host_cap_buf && rd + pos + take <= ctx->host_cap_max) {
            memcpy(ctx->host_cap_buf + rd + pos, ctx->ring + idx, take);
        }
        pos += take;
    }
    if (avail > 0u) {
        __atomic_store_n(&st->file_ring_rd, wr, __ATOMIC_RELEASE);
        __atomic_store_n(&st->file_bytes_done, wr, __ATOMIC_RELEASE);
    }
}
#endif

static uint32_t hil_ring_want_for_size(uint32_t exp_bytes, uint32_t cap_max) {
    uint32_t want = cap_max;
    if (exp_bytes <= 65536u) want = 65536u;
    else if (exp_bytes <= 262144u) want = 262144u;
    else if (exp_bytes <= 524288u) want = 524288u;
    if (want > cap_max) want = cap_max;
    return want;
}

static void hil_file_worker_tick(volatile Z8HilCtrlState *st, char active_drv) {
    if (__atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE) == Z8_HIL_FILE_ERROR) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&st->file_producer, __ATOMIC_ACQUIRE)) return;
        hil_file_ctx_release(st);
    }
    uint32_t rgen = __atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE);
    if (rgen != st->file_ack_gen) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&st->file_producer, __ATOMIC_ACQUIRE)) return;
        uint32_t op = st->file_req_op;
        if (op == Z8_HIL_SUB_FILE_ABORT) {
            hil_file_ctx_release(st);
            st->file_err = 0u;
            __atomic_store_n(&st->file_state, Z8_HIL_FILE_IDLE, __ATOMIC_RELEASE);
            __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }
        char drv = (st->file_drive == 'A' || st->file_drive == 'B') ? st->file_drive : active_drv;
        int on_root = (st->file_flags & 1u) != 0u;
        int is_fw   = (st->file_flags & 2u) != 0u;
        int auto_up = (st->file_flags & 4u) != 0u;
        char fname[40];
        for (uint32_t i = 0u; i < 39u; ++i) fname[i] = st->file_name[i];
        fname[39] = '\0';

        if (op == Z8_HIL_SUB_CLEAN_FW) {
            hil_file_ctx_release(st);
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 1, 0u);
            if (!ctx) {
                st->file_err = Z8_HIL_ERR_ALLOC_FAIL;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            } else {
#ifdef Z8_USB_DEBUG_HOST_TEST
                if (g_hil_host_env && g_hil_host_env->card_remove_glob_fw) {
                    (void)g_hil_host_env->card_remove_glob_fw(drv, NULL);
                }
#else
                hil_remove_stale_fw_on_drive(ctx, drv, NULL);
#endif
                hil_file_ctx_release(st);
                st->file_err = Z8_HIL_ERR_NONE;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_DONE, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }

        if (op == Z8_HIL_SUB_FILE_BEGIN) {
            hil_file_ctx_release(st);
            uint32_t ring_want = hil_ring_want_for_size(st->file_expected_bytes, Z8_HIL_RING_MAX_BYTES);
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 1, ring_want);
            if (!ctx) {
                st->file_err = Z8_HIL_ERR_ALLOC_FAIL;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
                __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
                return;
            }
            hil_build_card_path(ctx->tmp_path, drv, on_root, "HILSTAGE.TMP");
            hil_build_card_path(ctx->dst_path, drv, on_root, fname);
            ctx->stream_crc = 0u;
#ifdef Z8_USB_DEBUG_HOST_TEST
            if (st->file_expected_bytes > 0u && st->file_expected_bytes <= 16u * 1024u * 1024u) {
                ctx->host_cap_buf = (uint8_t *)hil_heap_alloc(st->file_expected_bytes);
                if (ctx->host_cap_buf) ctx->host_cap_max = st->file_expected_bytes;
            }
            ctx->fd = 1;
            st->file_err = Z8_HIL_ERR_NONE;
            __atomic_store_n(&st->file_state, Z8_HIL_FILE_STREAMING, __ATOMIC_RELEASE);
#else
            ctx->fd = HIL_ROM_CARD_OPEN(ctx->tmp_path, 0x301u, 0x20u);
            if (ctx->fd < 0 || (uint32_t)ctx->fd == 0x7fff0000u) {
                hil_file_ctx_release(st);
                st->file_err = Z8_HIL_ERR_CARD_OPEN;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            } else {
                st->file_err = Z8_HIL_ERR_NONE;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_STREAMING, __ATOMIC_RELEASE);
            }
#endif
            __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }

        if (op == Z8_HIL_SUB_FILE_COMMIT) {
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 0, 0u);
            if (!ctx || st->file_state != Z8_HIL_FILE_STREAMING) {
                hil_file_ctx_release(st);
                st->file_err = Z8_HIL_ERR_CARD_OPEN;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
                __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
                return;
            }
            __atomic_store_n(&st->file_state, Z8_HIL_FILE_COMMITTING, __ATOMIC_RELEASE);
#ifdef Z8_USB_DEBUG_HOST_TEST
            hil_host_drain_ring(st, ctx);
            st->file_actual_crc32 = ctx->stream_crc;
            if (st->file_bytes_done != st->file_expected_bytes) {
                st->file_err = Z8_HIL_ERR_SIZE_MISMATCH;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            } else if (ctx->stream_crc != st->file_expected_crc32) {
                st->file_err = Z8_HIL_ERR_CRC_MISMATCH;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            } else {
                if (g_hil_host_env && g_hil_host_env->card_write_file) {
                    const uint8_t *wbuf = ctx->host_cap_buf ? ctx->host_cap_buf : ctx->ring;
                    (void)g_hil_host_env->card_write_file(ctx->dst_path, wbuf, st->file_bytes_done);
                }
                if (is_fw && g_hil_host_env && g_hil_host_env->card_remove_glob_fw) {
                    (void)g_hil_host_env->card_remove_glob_fw(drv, fname);
                }
                st->file_err = Z8_HIL_ERR_NONE;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_DONE, __ATOMIC_RELEASE);
                if (!on_root && hil_is_facegal_name(fname)) {
                    volatile Z8NfControlState *nfc_fg = z8_nf_ctrl();
                    if (nfc_fg) {
                        uint32_t dm = __atomic_load_n(&nfc_fg->save_dirty_mask, __ATOMIC_ACQUIRE);
                        __atomic_store_n(&nfc_fg->save_dirty_mask, dm | Z8_NF_ACT_RELOAD_FACE, __ATOMIC_RELEASE);
                    }
                }
                if (auto_up) {
                    st->seq_req_cmd = Z8_HIL_SEQ_FW_UPDATE;
                    __atomic_store_n(&st->seq_req_gen, st->seq_req_gen + 1u, __ATOMIC_RELEASE);
                }
            }
            hil_file_ctx_release(st);
#else
            int ok = hil_drain_ring_to_fd(st, ctx, ctx->ring_size);
            uint32_t cl = HIL_ROM_CARD_CLOSE(ctx->fd);
            ctx->fd = -1;
            if (ok && cl == 0u && st->file_bytes_done == st->file_expected_bytes &&
                ctx->stream_crc == st->file_expected_crc32) {
                st->file_bytes_done = 0u;
                ok = hil_verify_file_stream(st, ctx, ctx->tmp_path,
                                            st->file_expected_bytes, st->file_expected_crc32);
                if (ok) {
                    if (!is_fw) (void)HIL_ROM_CARD_REMOVE(ctx->dst_path);
                    if (HIL_ROM_CARD_RENAME(ctx->tmp_path, ctx->dst_path) != 0u) {
                        ok = 0;
                        st->file_err = Z8_HIL_ERR_RENAME_FAIL;
                    } else if (is_fw) {
                        hil_remove_stale_fw_on_drive(ctx, drv, fname);
                    }
                }
            } else if (ok) {
                ok = 0;
                st->file_err = (cl != 0u) ? Z8_HIL_ERR_CARD_WRITE :
                               (st->file_bytes_done != st->file_expected_bytes)
                                   ? Z8_HIL_ERR_SIZE_MISMATCH : Z8_HIL_ERR_CRC_MISMATCH;
            }
            hil_file_ctx_release(st);
            if (ok) {
                st->file_err = Z8_HIL_ERR_NONE;
                if (!on_root && hil_is_facegal_name(fname)) {
                    volatile Z8NfControlState *nfc_fg = z8_nf_ctrl();
                    if (nfc_fg) {
                        uint32_t dm = __atomic_load_n(&nfc_fg->save_dirty_mask, __ATOMIC_ACQUIRE);
                        __atomic_store_n(&nfc_fg->save_dirty_mask, dm | Z8_NF_ACT_RELOAD_FACE, __ATOMIC_RELEASE);
                    }
                }
                if (auto_up) {
                    st->seq_req_cmd = Z8_HIL_SEQ_FW_UPDATE;
                    __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_RUNNING, __ATOMIC_RELEASE);
                    __atomic_store_n(&st->seq_req_gen, st->seq_req_gen + 1u, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_DONE, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            }
#endif
            __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }

        if (op == Z8_HIL_SUB_VERIFY_FW) {
            hil_file_ctx_release(st);
            uint32_t vwant = hil_ring_want_for_size(st->file_expected_bytes, Z8_HIL_CARD_IO_CHUNK);
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 1, vwant);
            if (!ctx) {
                st->file_err = Z8_HIL_ERR_ALLOC_FAIL;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
                __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
                return;
            }
            hil_build_card_path(ctx->dst_path, drv, 1, fname);
            __atomic_store_n(&st->file_state, Z8_HIL_FILE_VERIFYING, __ATOMIC_RELEASE);
            int ok = 0;
#ifdef Z8_USB_DEBUG_HOST_TEST
            if (g_hil_host_env && g_hil_host_env->card_read_file) {
                uint32_t got = 0u;
                uint8_t *rbuf = ctx->ring ? ctx->ring : ctx->io_buf;
                uint32_t rcap = ctx->ring ? ctx->ring_size : (uint32_t)sizeof(ctx->io_buf);
                if (g_hil_host_env->card_read_file(ctx->dst_path, rbuf, rcap, &got)) {
                    st->file_bytes_done = got;
                    st->file_actual_crc32 = hil_crc32_step(0u, rbuf, got);
                    ok = (got == st->file_expected_bytes &&
                          st->file_actual_crc32 == st->file_expected_crc32);
                    if (!ok) {
                        st->file_err = (got != st->file_expected_bytes)
                                           ? Z8_HIL_ERR_SIZE_MISMATCH : Z8_HIL_ERR_CRC_MISMATCH;
                    }
                } else {
                    st->file_err = Z8_HIL_ERR_CARD_OPEN;
                }
            }
            if (ok && g_hil_host_env && g_hil_host_env->card_remove_glob_fw) {
                (void)g_hil_host_env->card_remove_glob_fw(drv, fname);
            }
#else
            ok = hil_verify_file_stream(st, ctx, ctx->dst_path,
                                        st->file_expected_bytes, st->file_expected_crc32);
            if (ok) hil_remove_stale_fw_on_drive(ctx, drv, fname);
#endif
            hil_file_ctx_release(st);
            if (ok) {
                uint32_t bat = hil_fw_check_battery();
                uint16_t fcnt = 0u, ftype = 0u;
                hil_fw_propriety_check(&fcnt, &ftype);
                st->fw_battery_ok  = bat;
                st->fw_check_count = fcnt;
                st->fw_check_type  = ftype;
                st->file_err = Z8_HIL_ERR_NONE;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_DONE, __ATOMIC_RELEASE);
                if (auto_up) {
                    st->seq_req_cmd = Z8_HIL_SEQ_FW_UPDATE;
                    __atomic_store_n(&st->seq_req_gen, st->seq_req_gen + 1u, __ATOMIC_RELEASE);
                }
            } else {
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }

        __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
    }

    if (__atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE) == Z8_HIL_FILE_STREAMING) {
        Z8HilFileCtx *ctx = hil_file_ctx_get(st, 0, 0u);
        if (ctx) {
#ifdef Z8_USB_DEBUG_HOST_TEST
            hil_host_drain_ring(st, ctx);
#else
            if (!hil_drain_ring_to_fd(st, ctx, ctx->ring_size)) {
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
                if (ctx->fd >= 0 && (uint32_t)ctx->fd != 0x7fff0000u) {
                    (void)HIL_ROM_CARD_CLOSE(ctx->fd);
                    ctx->fd = -1;
                }
            }
#endif
        }
    }
}

int z8_hil_file_busy(void) {
    if (hil_quiesced() || z8_nf_is_safe_bypass()) return 0;
    const volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) return 0;
    if (__atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) !=
        __atomic_load_n(&st->file_ack_gen, __ATOMIC_ACQUIRE)) {
        return 2;
    }
    uint32_t fst = __atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE);
    if (fst == Z8_HIL_FILE_STREAMING) {
        uint32_t wr = __atomic_load_n(&st->file_ring_wr, __ATOMIC_ACQUIRE);
        uint32_t rd = __atomic_load_n(&st->file_ring_rd, __ATOMIC_ACQUIRE);
        if (wr != rd && __atomic_load_n(&st->file_ctx_va, __ATOMIC_ACQUIRE) != 0ULL) {
            return 2;
        }
        return 1;
    }
    if (fst == Z8_HIL_FILE_OPENING || fst == Z8_HIL_FILE_COMMITTING ||
        fst == Z8_HIL_FILE_VERIFYING || fst == Z8_HIL_FILE_CLEANING) {
        return 1;
    }
    return 0;
}

static uint32_t hil_ring_push(volatile Z8HilCtrlState *st,
                              uint32_t offset, uint32_t chunk_len, const uint8_t *src) {
    if (__atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE) != Z8_HIL_FILE_STREAMING ||
        __atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) != st->file_ack_gen ||
        __atomic_load_n(&st->file_reset, __ATOMIC_ACQUIRE)) {
        return NF_PTP_CLOSED;
    }
    Z8HilFileCtx *ctx = hil_file_ctx_get(st, 0, 0u);
    if (!ctx || !ctx->ring || !ctx->ring_size) return NF_PTP_CLOSED;
    if (offset > UINT32_MAX - chunk_len) return NF_PTP_ARGUMENT;
    uint32_t wr = st->file_ring_wr;
    uint32_t rd = __atomic_load_n(&st->file_ring_rd, __ATOMIC_ACQUIRE);
    if (offset == wr) {
        if (chunk_len > ctx->ring_size) return NF_PTP_ARGUMENT;
        uint32_t used = wr - rd;
        if (used > ctx->ring_size || chunk_len > ctx->ring_size - used) {
            return NF_PTP_BUSY;
        }
        if (wr > st->file_expected_bytes || chunk_len > st->file_expected_bytes - wr) {
            return NF_PTP_ARGUMENT;
        }
        uint32_t idx = wr & ctx->ring_mask;
        uint32_t first = ctx->ring_size - idx;
        if (first > chunk_len) first = chunk_len;
        memcpy(ctx->ring + idx, src, first);
        if (chunk_len > first) {
            memcpy(ctx->ring, src + first, chunk_len - first);
        }
        __atomic_store_n(&st->file_ring_wr, wr + chunk_len, __ATOMIC_RELEASE);
        return NF_PTP_OK;
    }
    if (offset + chunk_len == wr) {
        return NF_PTP_OK;
    }
    return NF_PTP_ARGUMENT;
}

static uint32_t hil_append_pinned(volatile Z8HilCtrlState *st,
                                  uint32_t offset, uint32_t chunk_len, const uint8_t *src) {
    __atomic_store_n(&st->file_producer, 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t rc = hil_ring_push(st, offset, chunk_len, src);
    __atomic_store_n(&st->file_producer, 0u, __ATOMIC_RELEASE);
    return rc;
}

uint32_t z8_hil_bulk_append(uint32_t offset, uint32_t chunk_len,
                            const uint8_t *src, uint32_t expected_crc) {
    if (!src || chunk_len == 0u || chunk_len > Z8_HIL_BULK_CHUNK_MAX) {
        return NF_PTP_ARGUMENT;
    }
    if (z8_nf_is_safe_bypass() || hil_quiesced()) {
        return NF_PTP_CLOSED;
    }
    volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) {
        return NF_PTP_CLOSED;
    }
    uint32_t fstate = __atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE);
    if (fstate == Z8_HIL_FILE_OPENING) return NF_PTP_BUSY;
    if (fstate != Z8_HIL_FILE_STREAMING) return NF_PTP_CLOSED;
    if (hil_crc32_step(0u, src, chunk_len) != expected_crc) return NF_PTP_INTEGRITY;
    uint32_t rc = hil_append_pinned(st, offset, chunk_len, src);
    if (rc == NF_PTP_OK) st->ptp_cmds_ok += 1u;
    return rc;
}

void z8_hil_worker_step(char active_drv) {
    volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) return;
    if (hil_quiesced() || z8_nf_is_safe_bypass()) {
        if (st->vkey_pushed_flag != 0u) {
            hil_arm_virtual_key(st, 0u, 0u, 0u, 0, 0, 0u);
            hil_vkey_worker_tick(st);
        }
        return;
    }
    hil_file_worker_tick(st, active_drv);
    hil_seq_worker_tick(st);
    hil_vkey_worker_tick(st);
}

/* ============================================================================
 * 6. NF_PTP_OP_HIL_CTRL (Op 10) Handler (Zero Card I/O on PTP Thread)
 * ============================================================================ */
static void hil_fill_ping_resp(volatile Z8HilCtrlState *st, uint8_t *out) {
    memset(out, 0, 96u);
    memcpy(out, "HIL1", 4u);
    hil_wr32(out + 4u,  Z8_HIL_CTRL_VERSION);
    hil_wr32(out + 8u,  hil_read_build_id());

    uint32_t page = 0u;
    uint16_t sel = 0u, cnt = 0u;
    hil_read_menu_state(&page, &sel, &cnt);
    st->last_menu_page = page;
    st->last_menu_sel  = sel;
    st->last_menu_cnt  = cnt;

    hil_wr32(out + 12u, page);
    hil_wr16(out + 16u, sel);
    hil_wr16(out + 18u, cnt);
    out[20] = (uint8_t)hil_in_liveview();
    out[21] = (uint8_t)hil_af_in_focus();
#ifndef Z8_USB_DEBUG_HOST_TEST
    const volatile Z8AiUiState *ui = hil_ai_ui();
    const volatile z8_faceprio_state_t *fp = hil_fp();
    out[22] = (ui->magic == Z8_AI_UI_STATE_MAGIC) ? (uint8_t)(ui->af_master_on ? 1u : 0u) : 0u;
    out[23] = (ui->magic == Z8_AI_UI_STATE_MAGIC) ? (uint8_t)ui->af_preset : 0u;
    out[24] = (fp->magic == Z8_FACEPRIO_STATE_MAGIC) ? (uint8_t)fp->mode : 0u;
    out[25] = (ui->magic == Z8_AI_UI_STATE_MAGIC) ? (uint8_t)(ui->fp_blue_box_on ? 1u : 0u) : 0u;
#endif
    out[26] = (uint8_t)st->seq_active_cmd;
    out[27] = (uint8_t)__atomic_load_n(&st->seq_state, __ATOMIC_ACQUIRE);

    hil_wr32(out + 28u, st->seq_err);
    uint64_t now = hil_now_us();
    uint32_t rem_ms = 0u;
    if (__atomic_load_n(&st->vkey_active, __ATOMIC_ACQUIRE) && st->vkey_expire_us > now) {
        rem_ms = (uint32_t)((st->vkey_expire_us - now) / UINT64_C(1000));
    }
    hil_wr32(out + 32u, rem_ms);
    hil_wr32(out + 36u, st->seq_step_count);
#ifndef Z8_USB_DEBUG_HOST_TEST
    const volatile z8_l2_ring_trace_t *l2 = hil_l2t();
    hil_wr32(out + 40u, (l2->hdr.magic == Z8_L2_TRACE_MAGIC) ? l2->hdr.state : 0u);
    hil_wr32(out + 44u, (l2->hdr.magic == Z8_L2_TRACE_MAGIC) ? l2->hdr.frames_written : 0u);

    const volatile Z8AfB1State *b1 = hil_b1();
    const volatile z8_aft1_ring_t *aft = hil_aft1_buf();
    uint32_t aft_ok = (b1->magic == Z8_AF_B1_MAGIC && aft->hdr.magic == Z8_AFT1_MAGIC) ? 1u : 0u;
    hil_wr32(out + 48u, aft_ok ? aft->hdr.state : 0u);
    hil_wr32(out + 52u, aft_ok ? aft->hdr.frames_written : 0u);
#endif
    hil_wr32(out + 56u, __atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE));
    hil_wr32(out + 60u, st->file_err);
    hil_wr32(out + 64u, __atomic_load_n(&st->file_bytes_done, __ATOMIC_ACQUIRE));
    hil_wr32(out + 68u, st->file_actual_crc32);
    hil_wr32(out + 72u, st->fw_battery_ok);
    hil_wr16(out + 76u, st->fw_check_count);
    hil_wr16(out + 78u, st->fw_check_type);
    hil_wr32(out + 80u, st->vkey_inject_frames);
    hil_wr32(out + 84u, st->tune_generations);
    hil_wr32(out + 88u, st->ptp_cmds_ok);
    hil_wr32(out + 92u, Z8_HIL_CTRL_MAGIC);
}

uint32_t z8_hil_ptp_handle(const uint8_t *in, uint32_t bytes, uint8_t *out, uint32_t *count) {
    if (!in || !out || !count || bytes < 8u || *count < 96u) {
        if (count) *count = 0u;
        return NF_PTP_ARGUMENT;
    }
    if (z8_nf_is_safe_bypass()) {
        *count = 0u;
        return NF_PTP_CLOSED;
    }
    if (hil_rd32(in) != Z8_HIL_CTRL_MAGIC) {
        *count = 0u;
        return NF_PTP_ARGUMENT;
    }
    uint32_t subop = hil_rd32(in + 4u);
    const uint8_t *pay = in + 8u;
    uint32_t plen = bytes - 8u;

    volatile Z8HilCtrlState *st = hil_ensure_init();
    st->ptp_cmds_ok += 1u;

    if (st->seq_req_cmd >= Z8_HIL_SEQ_FW_UPDATE &&
        (st->seq_state == Z8_HIL_SEQ_ST_RUNNING || st->seq_req_gen != st->seq_ack_gen) &&
        subop != Z8_HIL_SUB_PING &&
        !(subop == Z8_HIL_SUB_SEQ_START && plen == 4u && hil_rd32(pay) == 0u)) {
        return NF_PTP_BUSY;
    }

    if (subop == Z8_HIL_SUB_PING) {
        if (plen != 0u) return NF_PTP_ARGUMENT;
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_VIRTUAL_KEY) {
        if (plen != 20u) return NF_PTP_ARGUMENT;
        uint32_t w0     = hil_rd32(pay + 0u);
        uint32_t w1     = hil_rd32(pay + 4u);
        uint32_t w2     = hil_rd32(pay + 8u);
        int16_t  d_main = hil_rds16(pay + 12u);
        int16_t  d_sub  = hil_rds16(pay + 14u);
        uint32_t dur_ms = hil_rd32(pay + 16u);
        if (dur_ms == 0u && w0 == 0u && w1 == 0u && w2 == 0u && d_main == 0 && d_sub == 0 &&
            st->seq_state == Z8_HIL_SEQ_ST_RUNNING) {
            st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ABORTED, __ATOMIC_RELEASE);
        }
        hil_arm_virtual_key(st, w0, w1, w2, d_main, d_sub, dur_ms);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

#ifndef Z8_USB_DEBUG_HOST_TEST
    if (subop == Z8_HIL_SUB_SET_AI_MODE) {
        if (plen != 24u) return NF_PTP_ARGUMENT;
        uint32_t flags       = hil_rd32(pay + 0u);
        uint32_t af_master   = pay[4] ? 1u : 0u;
        uint32_t af_preset   = pay[5];
        uint32_t wave2_on    = pay[6] ? 1u : 0u;
        uint32_t fp_mode     = pay[7];
        uint32_t pol_mask    = hil_rd32(pay + 8u);
        uint32_t b1_mask     = hil_rd32(pay + 12u);
        uint32_t blue_box    = pay[16] ? 1u : 0u;
        uint32_t sensitivity = pay[17];
        uint32_t multi_vip   = pay[18];
        uint32_t auto_learn  = pay[19] ? 1u : 0u;
        uint32_t persist     = (flags & Z8_HIL_AIMODE_PERSIST_CARD) != 0u;
        uint32_t quiesce_af  = (flags & Z8_HIL_AIMODE_QUIESCE_AF) != 0u;
        uint32_t reset_trk   = (flags & (Z8_HIL_AIMODE_QUIESCE_AF | Z8_HIL_AIMODE_RESET_TRACK)) != 0u;
        volatile Z8NfControlState *nfc = z8_nf_ctrl();
        if (nfc && nfc->magic == Z8_NF_CTRL_MAGIC) {
            uint32_t em = __atomic_load_n(&nfc->enabled_mask, __ATOMIC_ACQUIRE);
            const uint32_t af_bits = (Z8_NF_MOD_FACEPRIO | Z8_NF_MOD_SUBJ_POLICY | Z8_NF_MOD_AF_B1);
            if (quiesce_af) {
                em &= ~af_bits;
                z8_cv_thresh_quiesce_stock();
            } else {
                if ((flags & Z8_HIL_AIMODE_APPLY_AF) != 0u) {
                    if (af_master != 0u) {
                        em |= af_bits;
                    } else {
                        em &= ~Z8_NF_MOD_SUBJ_POLICY;
                        if (((flags & Z8_HIL_AIMODE_APPLY_FP) != 0u) && fp_mode == 0u) {
                            em &= ~Z8_NF_MOD_AF_B1;
                        }
                    }
                }
                if ((flags & Z8_HIL_AIMODE_APPLY_FP) != 0u && fp_mode != 0u) {
                    em |= Z8_NF_MOD_FACEPRIO;
                }
            }
            __atomic_store_n(&nfc->enabled_mask, em, __ATOMIC_RELEASE);
        }
        if (flags & Z8_HIL_AIMODE_APPLY_AF) {
            if (persist) {
                ext_cfg_apply_af_opt(af_master, af_preset, pol_mask, b1_mask, wave2_on);
            } else {
                z8_allinone_apply_af_ui(af_master, af_preset, pol_mask, b1_mask, wave2_on);
            }
        }
        if (flags & Z8_HIL_AIMODE_APPLY_FP) {
            uint32_t cur_hk = (hil_ai_ui()->magic == Z8_AI_UI_STATE_MAGIC)
                                ? hil_ai_ui()->fp_hotkey_btn : 0u;
            if (persist) {
                ext_cfg_apply_faceprio(fp_mode, blue_box, sensitivity, multi_vip, cur_hk);
                ext_cfg_apply_face_auto_learn(auto_learn);
            } else {
                z8_ai_ui_ensure_init();
                volatile Z8AiUiState *ui = hil_ai_ui();
                ui->fp_blue_box_on      = blue_box;
                ui->fp_sensitivity      = (sensitivity < 3u) ? sensitivity : 1u;
                ui->fp_multi_vip_policy = (multi_vip < 2u) ? multi_vip : 0u;
                ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON] = auto_learn;
                volatile z8_faceprio_state_t *fp = hil_fp();
                if (fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
                    __atomic_store_n(&fp->mode, (fp_mode <= 3u) ? fp_mode : 0u, __ATOMIC_RELEASE);
                }
            }
        }
        if (reset_trk) {
            if (nfc) {
                uint32_t ep = __atomic_load_n(&nfc->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE);
                __atomic_store_n(&nfc->reserved[Z8_NF_RES_AF_RESET_EPOCH], ep + 1u, __ATOMIC_RELEASE);
            }
            volatile Z8AiUiState *ui_r = hil_ai_ui();
            if (ui_r && ui_r->magic == Z8_AI_UI_STATE_MAGIC) {
                __atomic_store_n(&ui_r->fp_active_vip_blue, 0u, __ATOMIC_RELEASE);
                ui_r->fp_active_vip_person = -1;
                ui_r->fp_active_vip_gid    = -1;
                ui_r->fp_active_vip_rank   = 255u;
            }
            volatile z8_subject_policy_state_t *pol_r = hil_pol();
            if (pol_r->magic == Z8_SUBJ_POLICY_MAGIC) {
                z8_pol_v2_ext_t *v2_r = (z8_pol_v2_ext_t *)(uintptr_t)&pol_r->reserved[0];
                pol_r->active_gid         = -1;
                pol_r->active_family      = Z8_POL_FAM_OTHER;
                pol_r->active_seen_frames = 0u;
                pol_r->coast_active       = 0u;
                pol_r->coast_frames       = 0u;
                pol_r->pending_gid        = -1;
                pol_r->pending_streak     = 0u;
                pol_r->track_valid        = 0u;
                pol_r->part_active_cat    = Z8_CAT_NONE;
                pol_r->part_pending_cat   = Z8_CAT_NONE;
                pol_r->pre_occl_count     = 0u;
                pol_r->last_chosen_gid    = -1;
                v2_r->active_depth_bin    = -1;
                v2_r->active_depth_q4     = -1;
                v2_r->part_up_cat         = Z8_CAT_NONE;
                v2_r->part_up_streak      = 0u;
                v2_r->depth_valid_streak  = 0u;
                v2_r->kin_fast_vx_q8      = 0;
                v2_r->kin_fast_vy_q8      = 0;
                v2_r->active_vz_q4        = 0;
                v2_r->anat_pose_lock      = 0u;
                v2_r->vip_kin_armed       = 0u;
                v2_r->depth_spike_streak  = 0u;
                v2_r->_pad16e             = 0u;
                v2_r->reserved[0]        &= UINT32_C(0x0003FFE0);
            }
            volatile Z8AfB1State *b1_r = hil_b1();
            if (b1_r->magic == Z8_AF_B1_MAGIC) {
                b1_r->bias_gid             = -1;
                b1_r->bias_inited          = 0u;
                b1_r->filt_inited          = 0u;
                b1_r->filt_x_q8            = (int32_t)(0xFFu << 24);
                b1_r->filt_y_q8            = (int32_t)((0xFFu << 24) | (0xFFu << 16) | 0xFFu);
                b1_r->pol_coast_active     = 0u;
                b1_r->pol_pan_active       = 0u;
                b1_r->pol_coast_gid        = -1;
                b1_r->coast_start_us       = 0ULL;
                b1_r->coast_cache.valid    = 0u;
                b1_r->coast_cache.group_id = -1;
                b1_r->coast_cache.w        = 0;
                b1_r->wave2_mbox.seq       = 0u;
                b1_r->wave2_mbox.group_id  = -1;
            }
            volatile z8_faceprio_state_t *fp_r = hil_fp();
            if (fp_r->magic == Z8_FACEPRIO_STATE_MAGIC) {
                fp_r->hyst_active_gid     = -1;
                fp_r->hyst_pending_gid    = -1;
                fp_r->hyst_confirm_streak = 0u;
                fp_r->hyst_hold_remaining = 0u;
                fp_r->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK]  = 255u;
                fp_r->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] = 255u;
                uint32_t rseq = fp_r->reid_out.seq;
                fp_r->reid_out.seq = (rseq + 1u) | 1u;
                hil_dmb_ishst();
                fp_r->reid_out.matched_gid     = -1;
                fp_r->reid_out.matched_person  = -1;
                fp_r->reid_out.matched_sim_q15 = -32768;
                fp_r->reid_out.second_sim_q15  = -32768;
                hil_dmb_ishst();
                fp_r->reid_out.seq = (rseq + 2u) & ~1u;
            }
            volatile z8_fp_a0_state_t *a0_r = (volatile z8_fp_a0_state_t *)(uintptr_t)Z8_FP_A0_STATE_VA;
            if (a0_r && a0_r->magic == Z8_FP_A0_STATE_MAGIC) {
                a0_r->handled_valid         = 0u;
                a0_r->handled_frame_id      = 0xFFFFFFFFu;
                a0_r->was_promoted          = 0u;
                a0_r->chosen_gid            = -1;
                a0_r->matched_person        = -1;
                a0_r->matched_rank          = 255u;
                a0_r->lease_until_ms        = 0u;
                a0_r->prev_man_active       = 0u;
                a0_r->prev_enroll_active    = 0u;
                a0_r->shadow_coast_age      = 0xFFu;
                a0_r->shadow_meta           = 0xFFu;
                a0_r->shadow_cx_q2          = 0;
                a0_r->shadow_cy_q2          = 0;
                a0_r->shadow_vx_q2          = 0;
                a0_r->shadow_vy_q2          = 0;
                a0_r->shadow_w_h2           = 0u;
                a0_r->shadow_h_h2           = 0u;
                a0_r->shadow_bystander_mask = (31u << 26u);
            }
        }
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_TUNE_PARAMS) {
        if (plen != 48u) return NF_PTP_ARGUMENT;
        uint32_t mask        = hil_rd32(pay + 0u);
        uint32_t hyst_pct    = hil_rd16(pay + 4u);
        uint32_t norm_cfm    = pay[6];
        uint32_t decoy_cfm   = pay[7];
        uint32_t pan_cfm     = pay[8];
        uint32_t coast_frm   = pay[9];
        uint32_t part_down   = pay[10];
        uint32_t depth_jump  = pay[11];
        uint32_t pan_shift   = hil_rd16(pay + 12u);
        uint32_t body_shr    = pay[14];
        uint32_t head_shr    = pay[15];
        uint32_t pol_fmask   = hil_rd32(pay + 16u);
        uint32_t b1_fmask    = hil_rd32(pay + 20u);
        uint32_t b1_coast_us = hil_rd32(pay + 24u);
        uint16_t b1_dgap     = hil_rd16(pay + 28u);
        uint16_t b1_min_px   = hil_rd16(pay + 30u);
        int32_t  fp_sim_q15  = (int32_t)hil_rd32(pay + 32u);
        int32_t  fp_mrg_q15  = (int32_t)hil_rd32(pay + 36u);
        uint32_t fp_cfm      = pay[40];
        uint32_t fp_hold     = pay[41];
        uint32_t b1_shadow   = pay[42];

        volatile z8_subject_policy_state_t *pol = hil_pol();
        if (pol->magic == Z8_SUBJ_POLICY_MAGIC) {
            z8_pol_v2_ext_t *v2 = (z8_pol_v2_ext_t *)(uintptr_t)&pol->reserved[0];
            if ((mask & Z8_HIL_TUNE_POL_HYST) && hyst_pct >= 1u && hyst_pct <= 200u)
                pol->hyst_margin_pct = hyst_pct;
            if (mask & Z8_HIL_TUNE_POL_CONFIRM) {
                if (norm_cfm >= 1u && norm_cfm <= 60u)   pol->normal_confirm_frames = norm_cfm;
                if (decoy_cfm >= 1u && decoy_cfm <= 120u) pol->decoy_confirm_frames = decoy_cfm;
                if (pan_cfm >= 1u && pan_cfm <= 30u)     pol->pan_confirm_frames    = pan_cfm;
            }
            if ((mask & Z8_HIL_TUNE_POL_COAST) && coast_frm >= 1u && coast_frm <= 120u)
                pol->coast_max_frames = coast_frm;
            if ((mask & Z8_HIL_TUNE_POL_PAN) && pan_shift >= 1u && pan_shift <= 2048u)
                pol->pan_shift_thresh_q12 = pan_shift;
            if ((mask & Z8_HIL_TUNE_POL_PART_DOWN) && part_down >= 1u && part_down <= 30u)
                pol->part_downgrade_frames = part_down;
            if ((mask & Z8_HIL_TUNE_POL_DEPTH_JUMP) && depth_jump >= 1u && depth_jump <= 29u)
                v2->depth_jump_bins = depth_jump;
            if (mask & Z8_HIL_TUNE_POL_FEAT_MASK)
                pol->feature_mask = pol_fmask & Z8_POL_V2_FEAT_ALL;
        }

        volatile Z8AfB1State *b1 = hil_b1();
        if (b1->magic == Z8_AF_B1_MAGIC) {
            if (mask & Z8_HIL_TUNE_B1_SHRINKS) {
                if (body_shr >= 55u && body_shr <= 100u) b1->body_shrink_pct = (uint16_t)body_shr;
                if (head_shr >= 65u && head_shr <= 100u) b1->head_shrink_pct = (uint16_t)head_shr;
            }
            if ((mask & Z8_HIL_TUNE_B1_DEPTH_GAP) && b1_dgap >= 1u && b1_dgap <= 29u)
                b1->depth_gap_bins = b1_dgap;
            if ((mask & Z8_HIL_TUNE_B1_MIN_ROI) && b1_min_px >= 4u && b1_min_px <= 64u)
                b1->min_roi_px = b1_min_px;
            if ((mask & Z8_HIL_TUNE_B1_COAST_US) && b1_coast_us >= 100000u && b1_coast_us <= 1000000u)
                b1->coast_cap_us = b1_coast_us;
            if (mask & Z8_HIL_TUNE_B1_FEAT_MASK)
                b1->feature_mask = b1_fmask & Z8_AF_B1_CONFIG_MASK;
            if (mask & Z8_HIL_TUNE_B1_SHADOW) {
                if (b1_shadow) b1->flags |= Z8_B1_FLAG_SHADOW_ONLY;
                else           b1->flags &= ~Z8_B1_FLAG_SHADOW_ONLY;
            }
        }

        volatile z8_faceprio_state_t *fp = hil_fp();
        if (fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
            if (mask & Z8_HIL_TUNE_FP_THRESH) {
                if (fp_sim_q15 >= 6554 && fp_sim_q15 <= 29491) fp->sim_thresh_q15 = fp_sim_q15;
                if (fp_mrg_q15 >= 0 && fp_mrg_q15 <= 16384)    fp->margin_q15     = fp_mrg_q15;
            }
            if (mask & Z8_HIL_TUNE_FP_HYST) {
                if (fp_cfm >= 1u && fp_cfm <= 16u)    fp->confirm_frames = fp_cfm;
                if (fp_hold >= 1u && fp_hold <= 240u) fp->hold_frames    = fp_hold;
            }
        }

        st->tune_generations += 1u;
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_TRACE_CTRL) {
        if (plen != 16u) return NF_PTP_ARGUMENT;
        uint32_t action      = pay[0];
        uint32_t mode        = pay[1];
        uint32_t wait_subj   = pay[2];
        uint32_t stride      = pay[3] ? pay[3] : 1u;
        uint32_t l2_max      = hil_rd16(pay + 4u);
        uint32_t aft1_max    = hil_rd16(pay + 6u);
        uint32_t shadow_only = pay[8];

        volatile z8_l2_ring_trace_t *l2 = hil_l2t();
        volatile Z8AfB1State *b1 = hil_b1();
        if (action == 0u) {
            z8_l2_trace_disarm(l2);
            z8_l2_trace_finalize_crc(l2);
            z8_af_b1_disarm_trace(b1);
        } else {
            if (action == 1u || action == 3u) {
                z8_l2_trace_arm(l2, mode, wait_subj, stride, l2_max);
            }
            if ((action == 2u || action == 3u) && hil_slot13_unused()) {
                if (b1->magic != Z8_AF_B1_MAGIC) {
                    b1->magic = Z8_AF_B1_MAGIC;
                    b1->version = 1u;
                }
                if (shadow_only) b1->flags |= Z8_B1_FLAG_SHADOW_ONLY;
                z8_af_b1_arm_trace(b1, hil_aft1_buf(), mode, stride, aft1_max);
            }
        }
        st->trace_ops_count += 1u;
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }
#endif /* !Z8_USB_DEBUG_HOST_TEST */

    if (subop == Z8_HIL_SUB_SEQ_START) {
        if (plen != 4u) return NF_PTP_ARGUMENT;
        uint32_t cmd = hil_rd32(pay);
        if (cmd > Z8_HIL_SEQ_FW_IDLE) return NF_PTP_ARGUMENT;
        if (cmd >= Z8_HIL_SEQ_FW_UPDATE && (hil_storage_reserved() || z8_hil_file_busy())) {
            return NF_PTP_BUSY;
        }
        if (cmd >= Z8_HIL_SEQ_PLAY_IDLE) {
            if (st->seq_state == Z8_HIL_SEQ_ST_RUNNING || st->seq_req_gen != st->seq_ack_gen ||
                st->file_req_gen != st->file_ack_gen || st->file_ctx_va || st->vkey_active ||
                (st->file_state != Z8_HIL_FILE_IDLE && st->file_state != Z8_HIL_FILE_DONE)) {
                return NF_PTP_BUSY;
            }
            if (cmd == Z8_HIL_SEQ_FW_IDLE &&
                (st->file_state != Z8_HIL_FILE_DONE || st->file_err ||
                 (st->file_flags & 7u) != 3u || !st->file_expected_bytes ||
                 st->file_expected_bytes != st->file_bytes_done ||
                 st->file_actual_crc32 != st->file_expected_crc32)) {
                return NF_PTP_ARGUMENT;
            }
        }
        st->seq_req_cmd = cmd;
        if (cmd != Z8_HIL_SEQ_NONE) {
            st->seq_err = Z8_HIL_ERR_NONE;
            __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_RUNNING, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&st->seq_req_gen, st->seq_req_gen + 1u, __ATOMIC_RELEASE);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_FILE_BEGIN || subop == Z8_HIL_SUB_VERIFY_FW ||
        subop == Z8_HIL_SUB_CLEAN_FW) {
        uint32_t page;
        uint16_t sel, cnt;
        hil_read_menu_state(&page, &sel, &cnt);
        if (hil_storage_reserved() || hil_playback_active() ||
            page == 0x2e0u || page == 0x2e1u || page == 0x2e6u || page == 0x2e8u ||
            st->seq_state == Z8_HIL_SEQ_ST_RUNNING || st->seq_req_gen != st->seq_ack_gen ||
            st->file_state == Z8_HIL_FILE_STREAMING) {
            return NF_PTP_BUSY;
        }
    }

    if (subop == Z8_HIL_SUB_FILE_BEGIN || subop == Z8_HIL_SUB_VERIFY_FW) {
        if (plen != 56u) return NF_PTP_ARGUMENT;
        if (__atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&st->file_ack_gen, __ATOMIC_ACQUIRE)) {
            return NF_PTP_BUSY;
        }
        uint32_t exp_bytes = hil_rd32(pay + 0u);
        uint32_t exp_crc   = hil_rd32(pay + 4u);
        uint32_t flags     = hil_rd32(pay + 8u);
        char     drv       = (char)pay[12];
        char     clean_nm[39];
        if (exp_bytes == 0u || !hil_sanitize_rel_name(pay + 16u, 38u, clean_nm)) {
            return NF_PTP_ARGUMENT;
        }
        st->file_expected_bytes = exp_bytes;
        st->file_expected_crc32 = exp_crc;
        st->file_flags          = flags;
        st->file_drive          = (drv == 'A' || drv == 'B') ? drv : 0;
        memcpy((void *)st->file_name, clean_nm, 39u);
        st->file_ring_wr        = 0u;
        st->file_ring_rd        = 0u;
        st->file_bytes_done     = 0u;
        st->file_actual_crc32   = 0u;
        st->file_err            = Z8_HIL_ERR_NONE;
        st->file_req_op         = subop;
        __atomic_store_n(&st->file_state,
                         (subop == Z8_HIL_SUB_FILE_BEGIN) ? Z8_HIL_FILE_OPENING : Z8_HIL_FILE_VERIFYING,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&st->file_req_gen, st->file_req_gen + 1u, __ATOMIC_RELEASE);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_FILE_CHUNK) {
        if (plen < 9u || plen > 1000u) return NF_PTP_ARGUMENT;
        uint32_t offset    = hil_rd32(pay + 0u);
        uint32_t chunk_len = hil_rd32(pay + 4u);
        if (chunk_len == 0u || chunk_len != plen - 8u) return NF_PTP_ARGUMENT;
        if (__atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE) != Z8_HIL_FILE_STREAMING) {
            return NF_PTP_BUSY;
        }
        uint32_t rc = hil_append_pinned(st, offset, chunk_len, pay + 8u);
        if (rc != NF_PTP_OK) return rc;
        memset(out, 0, 16u);
        memcpy(out, "HILC", 4u);
        hil_wr32(out + 4u, st->file_ring_wr);
        hil_wr32(out + 8u, __atomic_load_n(&st->file_bytes_done, __ATOMIC_ACQUIRE));
        hil_wr32(out + 12u, __atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE));
        *count = 16u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_FILE_COMMIT || subop == Z8_HIL_SUB_FILE_ABORT) {
        if (st->file_state != Z8_HIL_FILE_STREAMING) return NF_PTP_CLOSED;
        if (plen != 0u) return NF_PTP_ARGUMENT;
        if (__atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&st->file_ack_gen, __ATOMIC_ACQUIRE)) {
            return NF_PTP_BUSY;
        }
        st->file_req_op = subop;
        __atomic_store_n(&st->file_req_gen, st->file_req_gen + 1u, __ATOMIC_RELEASE);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_CLEAN_FW) {
        if (plen != 0u) return NF_PTP_ARGUMENT;
        if (__atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&st->file_ack_gen, __ATOMIC_ACQUIRE)) {
            return NF_PTP_BUSY;
        }
        st->file_drive = 0;
        st->file_req_op = Z8_HIL_SUB_CLEAN_FW;
        __atomic_store_n(&st->file_state, Z8_HIL_FILE_CLEANING, __ATOMIC_RELEASE);
        __atomic_store_n(&st->file_req_gen, st->file_req_gen + 1u, __ATOMIC_RELEASE);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_SET_CAM_SETTING) {
        if (plen != 8u) return NF_PTP_ARGUMENT;
        uint32_t flags = hil_rd32(pay + 0u);
        uint32_t p_sd  = pay[4];
        uint32_t v_sd  = pay[5];
        if ((flags & ~(Z8_HIL_CAMSET_APPLY_PHOTO_SD | Z8_HIL_CAMSET_APPLY_VIDEO_SD)) != 0u) {
            return NF_PTP_ARGUMENT;
        }
        if (((flags & Z8_HIL_CAMSET_APPLY_PHOTO_SD) && p_sd > 6u) ||
            ((flags & Z8_HIL_CAMSET_APPLY_VIDEO_SD) && v_sd > 6u)) {
            return NF_PTP_ARGUMENT;
        }
#ifdef Z8_USB_DEBUG_HOST_TEST
        if (g_hil_host_env) {
            if (flags & Z8_HIL_CAMSET_APPLY_PHOTO_SD) g_hil_host_env->photo_subj_detect = p_sd;
            if (flags & Z8_HIL_CAMSET_APPLY_VIDEO_SD) g_hil_host_env->video_subj_detect = v_sd;
        }
#else
        if (flags & Z8_HIL_CAMSET_APPLY_PHOTO_SD) {
            HIL_ROM_SET_CAM_SETTING(Z8_SET_ID_PHOTO_SUBJ_DETECT, p_sd);
        }
        if (flags & Z8_HIL_CAMSET_APPLY_VIDEO_SD) {
            HIL_ROM_SET_CAM_SETTING(Z8_SET_ID_VIDEO_SUBJ_DETECT, v_sd);
        }
#endif
        st->reserved_7c = (uint16_t)(((v_sd & 0xFFu) << 8u) | (p_sd & 0xFFu));
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    if (subop == Z8_HIL_SUB_SET_LIVE_MODE) {
        if (plen != 8u) return NF_PTP_ARGUMENT;
        uint32_t flags   = hil_rd32(pay + 0u);
        uint8_t  req     = pay[4] ? 1u : 0u;
        uint8_t  mute    = pay[5] ? 1u : 0u;
        uint8_t  pb_key  = (pay[6] == 0u) ? 0u : 9u;
        uint8_t  storage = (pay[7] == 2u) ? 2u : 0u;
        if ((flags & ~(Z8_HIL_LIVE_APPLY_CFG | Z8_HIL_LIVE_APPLY_STORAGE)) != 0u) {
            return NF_PTP_ARGUMENT;
        }
#ifdef Z8_USB_DEBUG_HOST_TEST
        if (g_hil_host_env) {
            if (flags & Z8_HIL_LIVE_APPLY_CFG) {
                g_hil_host_env->live_req    = req;
                g_hil_host_env->live_mute   = mute;
                g_hil_host_env->live_pb_key = pb_key;
            }
            if (flags & Z8_HIL_LIVE_APPLY_STORAGE) {
                g_hil_host_env->live_storage = storage;
            }
        }
#else
        if (flags & Z8_HIL_LIVE_APPLY_CFG) {
            ext_cfg_apply_live(req, mute, pb_key);
        }
        if (flags & Z8_HIL_LIVE_APPLY_STORAGE) {
            ext_cfg_apply_live_storage(storage);
        }
#endif
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

#ifndef Z8_USB_DEBUG_HOST_TEST
    if (subop == Z8_HIL_SUB_CV_THRESH) {
        return z8_cv_thresh_ptp_handle(pay, plen, out, count);
    }
#endif

    *count = 0u;
    return NF_PTP_UNSUPPORTED;
}

/* ============================================================================
 * 7. USB-Connected UI & Recording Unblock Gates (FW Update, Playback, Video Rec)
 *
 * Replaces only BL calls at UI / AppcDirectOperationApp USB gates:
 *   - 0x403ac448 (Page 0x2E0 Firmware Update row enablement)
 *   - 0x403f8a64 (UI-only Playback/View/Movie-UI USB gate; PTP protocol untouched)
 *   - 0x406182cc/380/46c/520/5d8 (Playback overlay sub-view PLAY handlers)
 *   - 0x40d3181c (AppcDirectOperationApp movie-rec PTP host-mode gate; preserves 0x2804 & UVC)
 *   - 0x40d42654 (AppcDirectOperationApp CanStartAction(0x0E) USB mode gate; preserves UVC)
 * ============================================================================ */
#ifdef Z8_USB_DEBUG_HOST_TEST
static inline uint32_t usb_unblock_rom_is_usb_connected(void) {
    return (g_hil_host_env && g_hil_host_env->usb_connected) ? 1u : 0u;
}
static inline uint32_t usb_unblock_rom_is_usb_prop3400(void) {
    return (g_hil_host_env && g_hil_host_env->usb_connected) ? 1u : 0u;
}
static inline uint32_t usb_unblock_rom_usb_mode(void) {
    if (!g_hil_host_env) return 0u;
    if (g_hil_host_env->usb_mode != 0u) return g_hil_host_env->usb_mode;
    return g_hil_host_env->usb_connected ? 1u : 0u;
}
static inline uint32_t usb_unblock_rom_is_ptp_host_mode(void) {
    return (g_hil_host_env && g_hil_host_env->usb_ptp_host_mode) ? 1u : 0u;
}
static inline uint32_t usb_unblock_rom_prop_3201(void) {
    return g_hil_host_env ? g_hil_host_env->usb_accessory_mode : 0u;
}
static inline int usb_unblock_safe_or_quiesced(void) {
    if (g_hil_host_env && g_hil_host_env->usb_quiesced) return 1;
    return z8_nf_is_safe_bypass();
}
static inline int usb_unblock_mtp_active(void) {
    return g_hil_host_env &&
           (g_hil_host_env->usb_mtp_delete_active != 0u ||
            g_hil_host_env->usb_mtp_busy != 0u);
}
#else
#define HIL_ROM_IS_USB_CONNECTED HIL_FN(0x403f8424, uint32_t (*)(void))
#define HIL_ROM_IS_USB_PROP3400  HIL_FN(0x4072ccb4, uint32_t (*)(void))
#define HIL_ROM_USB_MODE         HIL_FN(0x4072cce4, uint32_t (*)(void))
#define HIL_ROM_IS_PTP_HOST_MODE HIL_FN(0x4072cd44, uint32_t (*)(void))

static inline uint32_t usb_unblock_rom_is_usb_connected(void) {
    return HIL_ROM_IS_USB_CONNECTED() & 1u;
}
static inline uint32_t usb_unblock_rom_is_usb_prop3400(void) {
    return HIL_ROM_IS_USB_PROP3400() & 1u;
}
static inline uint32_t usb_unblock_rom_usb_mode(void) {
    return HIL_ROM_USB_MODE();
}
static inline uint32_t usb_unblock_rom_is_ptp_host_mode(void) {
    return HIL_ROM_IS_PTP_HOST_MODE() & 1u;
}
static inline uint32_t usb_unblock_rom_prop_3201(void) {
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A03D84520);
}
static int usb_unblock_safe_or_quiesced(void) {
    return hil_quiesced() || z8_nf_is_safe_bypass();
}
static inline int usb_unblock_mtp_active(void) {
    if (*(const volatile uint8_t *)(uintptr_t)UINT64_C(0x0A047CEC7C) != 0u) return 1;
    if (*(const volatile uint8_t *)(uintptr_t)UINT64_C(0x0A047D9FC8) != 0u) return 1;
    return 0;
}
#endif

static int usb_unblock_transfer_busy(void) {
    if (hil_storage_reserved()) return 1;
    const volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z8_HIL_CTRL_MAGIC) {
        uint32_t fs = __atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE);
        if (fs >= Z8_HIL_FILE_OPENING && fs <= Z8_HIL_FILE_CLEANING) return 1;
        if (__atomic_load_n(&st->file_ctx_va, __ATOMIC_ACQUIRE)) return 1;
        if (__atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&st->file_ack_gen, __ATOMIC_ACQUIRE)) {
            return 1;
        }
    }
    return 0;
}

uint32_t z8_usb_unblock_fwup_usb_check(void) {
    uint32_t usb = usb_unblock_rom_is_usb_connected();
    if (!usb) return 0u;
    if (usb_unblock_safe_or_quiesced()) return 1u;
    if (usb_unblock_rom_prop_3201() == 1u) return 1u;
    if (usb_unblock_transfer_busy()) return 1u;
    return 0u;
}

uint32_t z8_usb_unblock_pb_ok(void) {
    uint32_t host = usb_unblock_rom_is_ptp_host_mode();
    if (host) return 1u;
    if (usb_unblock_safe_or_quiesced()) return 0u;
    if (!usb_unblock_rom_is_usb_prop3400()) return 0u;
    if (usb_unblock_transfer_busy()) return 0u;
    return 1u;
}

uint32_t z8_usb_unblock_pb_subview_usb(void) {
    uint32_t usb = usb_unblock_rom_is_usb_connected();
    if (!usb) return 0u;
    if (usb_unblock_safe_or_quiesced()) return 1u;
    if (usb_unblock_transfer_busy()) return 1u;
    return 0u;
}

uint32_t z8_usb_unblock_movie_rec_ok(void) {
    uint32_t host = usb_unblock_rom_is_ptp_host_mode();
    if (host) return 1u;
    if (usb_unblock_safe_or_quiesced()) return 0u;
    if (usb_unblock_rom_usb_mode() != 1u) return 0u;
    if (usb_unblock_transfer_busy()) return 0u;
    return 1u;
}

uint32_t z8_usb_unblock_movie_rec_usb_mode(void) {
    uint32_t mode = usb_unblock_rom_usb_mode();
    if (mode != 1u) return mode; /* Preserve 0 (disconnected) and 2 (UVC/Webcam) */
    if (usb_unblock_safe_or_quiesced()) return 1u;
    if (usb_unblock_transfer_busy()) return 1u;
    return 0u;
}

int z8_hil_storage_active(void) {
    if (z8_hil_file_busy() || usb_unblock_mtp_active()) return 1;
    uint32_t page;
    uint16_t sel, cnt;
    hil_read_menu_state(&page, &sel, &cnt);
    if (page == 0x2e0u || page == 0x2e1u || page == 0x2e6u || page == 0x2e8u) return 1;
    const volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) return 0;
    return __atomic_load_n(&st->file_ctx_va, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&st->file_reset, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&st->seq_state, __ATOMIC_ACQUIRE) == Z8_HIL_SEQ_ST_RUNNING ||
           __atomic_load_n(&st->seq_req_gen, __ATOMIC_ACQUIRE) !=
           __atomic_load_n(&st->seq_ack_gen, __ATOMIC_ACQUIRE);
}

#ifndef Z8_USB_DEBUG_HOST_TEST
/* Strong USB-HIL override for z8_c2_req_reload_epoch() (replaces weak 0 stub in z8_bird_c2_hybrid.c)
 * so .BIN/.REQ files pushed via USB 0x95E4 reload immediately without a cold reboot. */
__attribute__((section(".hil_lab.text.reload_epoch"), noinline))
uint32_t z8_c2_req_reload_epoch(char *out_drive, char *out_name, uint32_t name_cap) {
    const volatile Z8HilCtrlState *h = (const volatile Z8HilCtrlState *)(uintptr_t)Z8_HIL_CTRL_VA;
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) return 0u;
    if (__atomic_load_n(&h->file_state, __ATOMIC_ACQUIRE) != (uint32_t)Z8_HIL_FILE_DONE) return 0u;
    uint32_t ack = __atomic_load_n(&h->file_ack_gen, __ATOMIC_ACQUIRE);
    if (out_drive) {
        char d = h->file_drive;
        *out_drive = (d == 'A' || d == 'B') ? d : 0;
    }
    if (out_name && name_cap > 0u) {
        uint32_t i = 0u;
        for (; i + 1u < name_cap && i < 38u; ++i) {
            char c = h->file_name[i];
            out_name[i] = c;
            if (!c) break;
        }
        out_name[i] = '\0';
    }
    return ack;
}
#endif
