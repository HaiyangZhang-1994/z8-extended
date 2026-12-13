/* SPDX-License-Identifier: MIT
 * Nikon Z8 Unified r113 (C 4.30 / 04.30.p0) Zero-Fenestra Pure-EL1
 * WinLab Hands-Free Auto-Control, Live AF Hot-Tuning, Card Staging & Auto-Update Engine.
 *
 * Linked strictly into .hil_ctrl (0x40A24000..0x40A28000, 16 KiB RX bank).
 * Compiles cleanly both for bare-metal AArch64 EL1 and for host ASan+UBSan (-DV71R7_HOST_TEST).
 */
#include "z8_hil_ctrl.h"
#include "z8_nf_shared.h"
#include "z8_nf_ptp.h"
#include "ext_menu.h"
#include "slotcard.h"
#include "z8_ai_ui_abi.h"
#include "z8_face_vault.h"
#include "z8_faceprio_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_subject_policy_abi.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_af_b1_abi.h"
#include "z8_l2_ring_trace_abi.h"
#include "z8_allinone_probe.h"
#include "z8_cv_thresh_abi.h"
#include <string.h>

/* ============================================================================
 * 1. Platform Bindings (Bare-Metal EL1 vs Host ASan+UBSan Test Harness)
 * ============================================================================ */

#define HIL_CTX_MAGIC UINT32_C(0x43464C48) /* 'HLFC' */

typedef struct Z8HilFileCtx {
    uint32_t magic;
    int32_t  fd;
    void    *self_raw;
    uint32_t stream_crc;
    char     tmp_path[64];
    char     dst_path[64];
    uint8_t  ring[Z8_HIL_RING_BYTES] __attribute__((aligned(64)));
    uint8_t  io_buf[32768]           __attribute__((aligned(64)));
    uint8_t  dir_buf[0x280]          __attribute__((aligned(64)));
} Z8HilFileCtx;

#ifdef V71R7_HOST_TEST
#include <stdlib.h>

static Z8HilCtrlState g_hil_host_state;
static Z8HilHostEnv  *g_hil_host_env = NULL;
static Z8AiUiState    g_hil_host_ai_ui;
static z8_faceprio_state_t       g_hil_host_fp;
static z8_subject_policy_state_t g_hil_host_pol;
static Z8AfB1State               g_hil_host_b1;
static z8_l2_ring_trace_t        g_hil_host_l2t;
static z8_aft1_ring_t            g_hil_host_aft1;
static z8_fp_a0_state_t         *g_hil_host_a0 = NULL;
static z8_fp_dv_mbox_t          *g_hil_host_dv = NULL;

void z8_hil_host_set_env(Z8HilHostEnv *env) {
    g_hil_host_env = env;
}

void z8_hil_set_host_mailboxes(void *a0_state, void *dv_mbox) {
    g_hil_host_a0 = (z8_fp_a0_state_t *)a0_state;
    g_hil_host_dv = (z8_fp_dv_mbox_t *)dv_mbox;
    (void)g_hil_host_dv;
}

void *z8_hil_host_pol_state(void) {
    return (void *)&g_hil_host_pol;
}

volatile Z8HilCtrlState *z8_hil_state(void) {
    return &g_hil_host_state;
}

static inline uint64_t hil_now_us(void) {
    return g_hil_host_env ? g_hil_host_env->now_us : UINT64_C(1000000);
}

static inline uint32_t hil_read_build_id(void) {
    return g_hil_host_env ? g_hil_host_env->build_id : UINT32_C(0x01042900);
}

static inline int hil_quiesced(void) {
    return 0;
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

static inline volatile Z8AiUiState *hil_ai_ui(void) { return &g_hil_host_ai_ui; }
static inline volatile z8_faceprio_state_t *hil_fp(void) { return &g_hil_host_fp; }
static inline volatile z8_subject_policy_state_t *hil_pol(void) { return &g_hil_host_pol; }
static inline volatile Z8AfB1State *hil_b1(void) { return &g_hil_host_b1; }
static inline volatile z8_l2_ring_trace_t *hil_l2t(void) { return &g_hil_host_l2t; }
static inline volatile z8_aft1_ring_t *hil_aft1_buf(void) { return &g_hil_host_aft1; }
static inline int hil_slot13_unused(void) { return 1; }
#ifndef Z8_CV_THRESH_HOST_TEST
void z8_cv_thresh_reset_dormant(void) {}
void z8_cv_thresh_quiesce_stock(void) {}
uint32_t z8_cv_thresh_ptp_handle(const uint8_t *pay, uint32_t plen,
                                 uint8_t *out, uint32_t *count) {
    (void)pay; (void)plen; (void)out;
    if (count) *count = 0u;
    return NF_PTP_UNSUPPORTED;
}
#endif

#else /* Bare-metal Nikon Z8 C3.11 / C4.29 EL1 */

#define HIL_FN(a, t) ((t)(uintptr_t)UINT64_C(a))
#define HIL_ROM_CARD_OPEN    HIL_FN(0x402dd4f8, int32_t  (*)(const char *, uint32_t, uint32_t))
#define HIL_ROM_CARD_CLOSE   HIL_FN(0x402dd558, uint32_t (*)(int32_t))
#define HIL_ROM_CARD_READ    HIL_FN(0x402dd6c8, uint32_t (*)(int32_t, void *, uint32_t, uint32_t *))
#define HIL_ROM_CARD_WRITE   HIL_FN(0x402dd78c, uint32_t (*)(int32_t, const void *, uint32_t, uint32_t *, void *))
#define HIL_ROM_CARD_RENAME  HIL_FN(0x402dd9fc, uint32_t (*)(const char *, const char *))
#define HIL_ROM_CARD_REMOVE  HIL_FN(0x402dda4c, uint32_t (*)(const char *))
#define HIL_ROM_DIR_OPEN     HIL_FN(0x402ddc6c, uint32_t (*)(const char *, int32_t *))
#define HIL_ROM_DIR_NEXT     HIL_FN(0x402ddd1c, uint32_t (*)(int32_t, void *))
#define HIL_ROM_DIR_CLOSE    HIL_FN(0x402ddd6c, uint32_t (*)(int32_t))
#define HIL_ROM_HEAP_ALLOC   HIL_FN(0x40d2c408, void *(*)(uint32_t, uint32_t))
#define HIL_ROM_HEAP_FREE    HIL_FN(0x40d2c448, void (*)(void *))
#define HIL_ROM_KEY_POST     HIL_FN(0x40d271e4, void (*)(const void *))
#define HIL_ROM_KEY_GET      HIL_FN(0x40d27274, void (*)(void *))
#define HIL_ROM_FW_SCAN      HIL_FN(0x410227b8, uint32_t (*)(uint32_t, void *))
#define HIL_ROM_FW_SELECT    HIL_FN(0x410227d0, void (*)(uint32_t))
#define HIL_ROM_FW_PROPCHK   HIL_FN(0x410227e0, void (*)(void *))
#define HIL_ROM_FW_CHECK_BAT HIL_FN(0x410229e8, uint32_t (*)(void))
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

static inline void hil_dcache_clean(const void *buf, uint32_t n) {
    uintptr_t p = (uintptr_t)buf & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)buf + n;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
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

/* Exact C equivalent of run_nofenestra_faceprio_regress.py:menu_state() */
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
    /* 0x410229e8 returns 0 when battery is valid & sufficient (lvl <= 1), 1=low, 2=invalid */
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
    /* ScanUpdateFiles writes valid=1 at byte [10 + slot*8] for slots 0..19;
     * Slot 13 (0x0D) is Main Z8 Camera Firmware (Z_8_XXXX.BIN). */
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
#endif /* !V71R7_HOST_TEST */

/* ============================================================================
 * 2. Lifecycle, Safe Bypass Dormant Reset & Little-Endian Helpers
 * ============================================================================ */

static inline void hil_dmb_ishst(void) {
#ifdef V71R7_HOST_TEST
    __atomic_thread_fence(__ATOMIC_RELEASE);
#else
    __asm__ volatile("dmb ishst" ::: "memory");
#endif
}

static int hil_ascii_ieq(const char *a, const char *b) {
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
#ifdef V71R7_HOST_TEST
    uint32_t c = ~crc_acc;
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xedb88320));
        }
    }
    return ~c;
#else
    return sc_crc32(crc_acc, p, n);
#endif
}

static Z8HilFileCtx *hil_file_ctx_get(volatile Z8HilCtrlState *st, int create) {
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
    ctx->magic = HIL_CTX_MAGIC;
    __atomic_store_n(&st->file_ctx_va, (uint64_t)(uintptr_t)ctx, __ATOMIC_RELEASE);
    return ctx;
}

static void hil_file_ctx_release(volatile Z8HilCtrlState *st) {
    uint64_t va = __atomic_load_n(&st->file_ctx_va, __ATOMIC_ACQUIRE);
    if (va != 0ULL) {
        Z8HilFileCtx *ctx = (Z8HilFileCtx *)(uintptr_t)va;
        __atomic_store_n(&st->file_ctx_va, 0ULL, __ATOMIC_RELEASE);
#ifndef V71R7_HOST_TEST
        if (ctx->magic == HIL_CTX_MAGIC && ctx->fd >= 0 && (uint32_t)ctx->fd != 0x7fff0000u) {
            (void)HIL_ROM_CARD_CLOSE(ctx->fd);
            ctx->fd = -1;
        }
#endif
        if (ctx->magic == HIL_CTX_MAGIC) {
            ctx->magic = 0u;
            hil_heap_free(ctx->self_raw);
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

/* r128: Route USB virtual keys through z8_fp_on_key_decode() when enrollment or Sample Inspector
 * is active so hands-free USB OK/DISP/MENU/S1/S2 behave identically to physical body buttons! */
#if defined(__aarch64__) && !defined(Z8_HIL_HOST_TEST) && !defined(V71R7_HOST_TEST)
extern void z8_fp_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words);
__attribute__((section(".enroll_ux.r111"), noinline))
static void hil_feed_fp_key_hook(uint32_t *buf) {
    const volatile Z8AiUiState *u = (const volatile Z8AiUiState *)(uintptr_t)Z8_AI_UI_STATE_VA;
    const volatile Z8FaceVaultCtrl *vc = (const volatile Z8FaceVaultCtrl *)(uintptr_t)Z8_FACE_VAULT_CTRL_VA;
    int enr_act = (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC &&
                   __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE) != Z8_ENROLL_IDLE);
    int ins_act = (__atomic_load_n(&vc->magic, __ATOMIC_ACQUIRE) == Z8_FACE_VAULT_CTRL_MAGIC &&
                   __atomic_load_n(&vc->insp_active, __ATOMIC_ACQUIRE) != 0u);
    if (enr_act || ins_act) {
        uint8_t zraw[96];
        memset(zraw, 0, sizeof(zraw));
        z8_fp_on_key_decode(zraw, buf);
    }
}
#else
static inline void hil_feed_fp_key_hook(uint32_t *buf) { (void)buf; }
#endif

static void hil_release_pushed_vkey(volatile Z8HilCtrlState *st) {
    if (st->vkey_pushed_flag == 0u) return;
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
    st->vkey_pushed_w0   = 0u;
    st->vkey_pushed_w1   = 0u;
    st->vkey_pushed_w2   = 0u;
    st->vkey_pushed_flag = 0u;
    hil_feed_fp_key_hook(buf);
    hil_keymgr_post(buf);
}

void z8_hil_reset_dormant(void) {
    volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z8_HIL_CTRL_MAGIC) {
        hil_release_pushed_vkey(st);
        hil_file_ctx_release(st);
    }
    volatile uint32_t *w = (volatile uint32_t *)st;
    for (uint32_t i = 0u; i < sizeof(Z8HilCtrlState) / 4u; ++i) w[i] = 0u;
    z8_cv_thresh_reset_dormant();
}

/* ============================================================================
 * 3. Lock-Free Virtual Key & Shutter Engine (KeyMgr 0x40D271E4 + Hook 6 0x41020F80)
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

/* Single-writer CPU2 KeyMgr pusher: drives Nikon KeyMgr (0x40D27274/0x40D271E4) directly
 * at 50 Hz so virtual keys work on untouched real silicon with ZERO ExMCU SPI packets! */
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
        /* Strip our own previously latched virtual bits before inspecting physical body buttons */
        buf[0] &= ~st->vkey_pushed_w0;
        buf[1] &= ~st->vkey_pushed_w1;
        buf[2] &= ~st->vkey_pushed_w2;
        buf[4] = 0u;
        buf[5] = 0u;
        buf[6] = 0u;
        buf[7] = 0u;
        if ((buf[1] & UINT32_C(0x00008002)) != 0u) {
            __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
            st->vkey_w0 = 0u;
            st->vkey_w1 = 0u;
            st->vkey_w2 = 0u;
            st->vkey_pushed_w0   = 0u;
            st->vkey_pushed_w1   = 0u;
            st->vkey_pushed_w2   = 0u;
            st->vkey_pushed_flag = 0u;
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
        st->vkey_pushed_w0   = nw0;
        st->vkey_pushed_w1   = nw1;
        st->vkey_pushed_w2   = nw2;
        st->vkey_pushed_flag = 1u;
        hil_feed_fp_key_hook(buf);
        hil_keymgr_post(buf);
        st->vkey_inject_frames += 1u;
        __atomic_store_n(&st->vkey_ack_gen, rgen, __ATOMIC_RELEASE);
    }
}

void z8_hil_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words) {
    if (!raw_body || !decoded_words) return;
    volatile Z8HilCtrlState *st = z8_hil_state();
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_HIL_CTRL_MAGIC) return;
    if (z8_nf_is_safe_bypass()) return;

    /* Physical MENU (w1 bit 15) or Play (w1 bit 1) on body immediately aborts virtual holds! */
    uint32_t phys_abort = decoded_words[1] & UINT32_C(0x00008002);
    uint32_t active = __atomic_load_n(&st->vkey_active, __ATOMIC_ACQUIRE);
    if (phys_abort != 0u) {
        if (active || st->vkey_pushed_flag != 0u || st->seq_state == Z8_HIL_SEQ_ST_RUNNING) {
            __atomic_store_n(&st->vkey_active, 0u, __ATOMIC_RELEASE);
            st->vkey_w0 = 0u;
            st->vkey_w1 = 0u;
            st->vkey_w2 = 0u;
            st->vkey_pushed_w0   = 0u;
            st->vkey_pushed_w1   = 0u;
            st->vkey_pushed_w2   = 0u;
            st->vkey_pushed_flag = 0u;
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
        st->vkey_pushed_w0   = 0u;
        st->vkey_pushed_w1   = 0u;
        st->vkey_pushed_w2   = 0u;
        st->vkey_pushed_flag = 0u;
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
#define HIL_KEY_W1_MENU  UINT32_C(0x00008000)

static void hil_seq_pulse(volatile Z8HilCtrlState *st, uint32_t w0, uint32_t w1,
                          uint32_t hold_ms, uint32_t post_gap_ms) {
    hil_arm_virtual_key(st, w0, w1, 0u, 0, 0, hold_ms);
    st->seq_step_count += 1u;
    st->seq_next_step_us = hil_now_us() + (uint64_t)(hold_ms + post_gap_ms) * UINT64_C(1000);
}

static uint32_t hil_dir_toward(uint16_t cur, uint16_t cnt, uint16_t target) {
    if (cur == target || cnt == 0u) return HIL_KEY_W0_OK;
    if (cur < target) return HIL_KEY_W0_DOWN;
    return HIL_KEY_W0_UP;
}

static void hil_seq_worker_tick(volatile Z8HilCtrlState *st) {
    uint32_t rgen = __atomic_load_n(&st->seq_req_gen, __ATOMIC_ACQUIRE);
    if (rgen != st->seq_ack_gen) {
        uint32_t cmd = st->seq_req_cmd;
        __atomic_store_n(&st->seq_ack_gen, rgen, __ATOMIC_RELEASE);
        hil_arm_virtual_key(st, 0u, 0u, 0u, 0, 0, 0u);
        if (cmd == Z8_HIL_SEQ_NONE) {
            st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_IDLE, __ATOMIC_RELEASE);
            return;
        }
        st->seq_active_cmd   = cmd;
        st->seq_err          = Z8_HIL_ERR_NONE;
        st->seq_step_count   = 0u;
        st->seq_subphase     = 0u;
        st->seq_next_step_us = 0ULL;
        __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_RUNNING, __ATOMIC_RELEASE);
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

    /* Sequence 1: Cleanly exit any menu/playback back to LiveView standby */
    if (st->seq_active_cmd == Z8_HIL_SEQ_GOTO_LIVEVIEW) {
        if ((page == 0u || page == 0x5D7u) && hil_in_liveview()) {
            st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_DONE, __ATOMIC_RELEASE);
            return;
        }
        if (st->seq_step_count >= 10u) {
            st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            st->seq_err = Z8_HIL_ERR_SEQ_TIMEOUT;
            __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ERROR, __ATOMIC_RELEASE);
            return;
        }
        /* Half-press shutter S1 exits Nikon menus/playback directly to LiveView */
        hil_seq_pulse(st, HIL_KEY_W0_S1, 0u, 220u, 380u);
        return;
    }

    /* Sequence 2: Native Nikon Firmware Update (Setup 0x297 -> 0x2E6 -> 0x2E8 -> OK) */
    if (st->seq_active_cmd == Z8_HIL_SEQ_FW_UPDATE) {
        if (st->seq_subphase == 0u) {
            /* Wait until any pending config saves finish first */
            if (__atomic_load_n(&z8_nf_ctrl()->save_dirty_mask, __ATOMIC_ACQUIRE) != 0u &&
                st->seq_step_count < 8u) {
                st->seq_step_count += 1u;
                st->seq_next_step_us = now + UINT64_C(150000);
                return;
            }
            uint32_t bat = hil_fw_check_battery();
            uint16_t fcnt = 0u, ftype = 0u;
            hil_fw_propriety_check(&fcnt, &ftype);
            st->fw_battery_ok  = bat;
            st->fw_check_count = fcnt;
            st->fw_check_type  = ftype;
            if (!bat) {
                st->seq_active_cmd = Z8_HIL_SEQ_NONE;
                st->seq_err = Z8_HIL_ERR_LOW_BATTERY;
                __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ERROR, __ATOMIC_RELEASE);
                return;
            }
            if (fcnt != 1u || (ftype != Z8_HIL_FW_SLOT_MAIN_Z8 && ftype != 1u)) {
                st->seq_active_cmd = Z8_HIL_SEQ_NONE;
                st->seq_err = Z8_HIL_ERR_FW_PRECHECK;
                __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ERROR, __ATOMIC_RELEASE);
                return;
            }
            st->seq_step_count = 0u;
            st->seq_subphase   = 1u;
        }

        if (st->seq_step_count >= 40u) {
            st->seq_active_cmd = Z8_HIL_SEQ_NONE;
            st->seq_err = Z8_HIL_ERR_SEQ_TIMEOUT;
            __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ERROR, __ATOMIC_RELEASE);
            return;
        }

        if (page == 0u || page == 0x5D7u) {
            hil_seq_pulse(st, 0u, HIL_KEY_W1_MENU, 280u, 520u);
        } else if (page == 1u) {
            /* Left Tab rail: index 4 is Setup Menu (0x297) */
            if (sel == 4u) {
                hil_seq_pulse(st, HIL_KEY_W0_RIGHT, 0u, 240u, 420u);
            } else {
                hil_seq_pulse(st, hil_dir_toward(sel, cnt, 4u), 0u, 220u, 360u);
            }
        } else if (page == 0x297u) {
            /* Setup Menu: Firmware Version is the very last row (cnt - 1) */
            if (cnt > 0u && sel == (uint16_t)(cnt - 1u)) {
                hil_seq_pulse(st, HIL_KEY_W0_OK, 0u, 280u, 550u);
            } else if (sel == 0u) {
                hil_seq_pulse(st, HIL_KEY_W0_UP, 0u, 220u, 380u);
            } else if (cnt > 0u) {
                hil_seq_pulse(st, hil_dir_toward(sel, cnt, (uint16_t)(cnt - 1u)), 0u, 220u, 360u);
            } else {
                hil_seq_pulse(st, HIL_KEY_W0_UP, 0u, 220u, 380u);
            }
        } else if (page == 0x2E6u) {
            /* Firmware Version Page: Row 0 = Done, Row 1 = Update */
            if (cnt < 2u) {
                st->seq_active_cmd = Z8_HIL_SEQ_NONE;
                st->seq_err = Z8_HIL_ERR_NO_UPDATE_ROW;
                __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_ERROR, __ATOMIC_RELEASE);
                return;
            }
            if (sel == 1u) {
                hil_seq_pulse(st, HIL_KEY_W0_OK, 0u, 280u, 600u);
            } else {
                hil_seq_pulse(st, hil_dir_toward(sel, cnt, 1u), 0u, 220u, 380u);
            }
        } else if (page == 0x2E8u) {
            /* Firmware Update Confirmation Page: Row 0 = Yes, Row 1 = No */
            if (sel != 0u) {
                hil_seq_pulse(st, HIL_KEY_W0_UP, 0u, 220u, 380u);
            } else {
                /* Mark DONE before pulsing final OK because Nikon updater will quiesce USB! */
                st->seq_active_cmd = Z8_HIL_SEQ_NONE;
                __atomic_store_n(&st->seq_state, Z8_HIL_SEQ_ST_DONE, __ATOMIC_RELEASE);
                hil_seq_pulse(st, HIL_KEY_W0_OK, 0u, 320u, 800u);
            }
        } else {
            /* Back out of any other sub-page toward Setup Menu / Tab rail */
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
        static const char k_fen[10] = "FENESTRA\\";
        for (uint32_t i = 0u; i < 9u; ++i) out[at++] = k_fen[i];
    }
    while (name && *name && at < 63u) {
        out[at++] = *name++;
    }
    out[at] = '\0';
}

#ifndef V71R7_HOST_TEST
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
    /* Matches Z_8_*.BIN so stale Z_8_XXXX.BIN files never trigger 'many update files' */
    uint32_t len = 0u;
    while (s[len]) len++;
    if (len < 9u) return 0;
    if (s[0] != 'Z' || s[1] != '_' || s[2] != '8' || s[3] != '_') return 0;
    if (s[len - 4u] != '.' || s[len - 3u] != 'B' || s[len - 2u] != 'I' || s[len - 1u] != 'N') return 0;
    return 1;
}

static void hil_remove_stale_fw_on_drive(Z8HilFileCtx *ctx, char drv, const char *keep_upper) {
    char root[4];
    root[0] = (drv == 'B') ? 'B' : 'A';
    root[1] = ':'; root[2] = '\\'; root[3] = '\0';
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
    uint32_t total = 0u;
    uint32_t crc = 0u;
    int ok = 1;
    while (total < exp_bytes) {
        if (hil_quiesced()) { ok = 0; st->file_err = Z8_HIL_ERR_CARD_READ; break; }
        uint32_t want = exp_bytes - total;
        if (want > sizeof(ctx->io_buf)) want = (uint32_t)sizeof(ctx->io_buf);
        uint32_t got = 0u;
        uint32_t rc = HIL_ROM_CARD_READ(fd, ctx->io_buf, want, &got);
        if (rc != 0u || got == 0u) {
            ok = 0;
            st->file_err = (rc != 0u) ? Z8_HIL_ERR_CARD_READ : Z8_HIL_ERR_SIZE_MISMATCH;
            break;
        }
        crc = hil_crc32_step(crc, ctx->io_buf, got);
        total += got;
        __atomic_store_n(&st->file_bytes_done, total, __ATOMIC_RELEASE);
    }
    /* Ensure no trailing extra bytes */
    if (ok) {
        uint32_t extra = 0u;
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
    uint32_t wr = __atomic_load_n(&st->file_ring_wr, __ATOMIC_ACQUIRE);
    uint32_t rd = st->file_ring_rd;
    uint32_t avail = wr - rd;
    if (avail == 0u) return 1;
    if (avail > max_drain) avail = max_drain;

    uint32_t pos = 0u;
    while (pos < avail) {
        uint32_t idx = (rd + pos) & (Z8_HIL_RING_BYTES - 1u);
        uint32_t contig = Z8_HIL_RING_BYTES - idx;
        uint32_t take = avail - pos;
        if (take > contig) take = contig;
        if (take > sizeof(ctx->io_buf)) take = (uint32_t)sizeof(ctx->io_buf);
        memcpy(ctx->io_buf, ctx->ring + idx, take);
        ctx->stream_crc = hil_crc32_step(ctx->stream_crc, ctx->io_buf, take);
        hil_dcache_clean(ctx->io_buf, take);
        uint32_t done = 0u;
        uint32_t rc = HIL_ROM_CARD_WRITE(ctx->fd, ctx->io_buf, take, &done, NULL);
        if (rc != 0u || done != take) {
            st->file_err = Z8_HIL_ERR_CARD_WRITE;
            return 0;
        }
        pos += take;
    }
    rd += avail;
    __atomic_store_n(&st->file_ring_rd, rd, __ATOMIC_RELEASE);
    __atomic_store_n(&st->file_bytes_done, rd, __ATOMIC_RELEASE);
    return 1;
}
#endif /* !V71R7_HOST_TEST */

static void hil_file_worker_tick(volatile Z8HilCtrlState *st, char active_drv) {
    uint32_t rgen = __atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE);
    if (rgen != st->file_ack_gen) {
        uint32_t op = st->file_req_op;
        char drv = (st->file_drive == 'A' || st->file_drive == 'B') ? st->file_drive : active_drv;
        int on_root = (st->file_flags & 1u) != 0u;
        int is_fw   = (st->file_flags & 2u) != 0u;
        int auto_up = (st->file_flags & 4u) != 0u;
        char fname[40];
        for (uint32_t i = 0u; i < 39u; ++i) fname[i] = st->file_name[i];
        fname[39] = '\0';

        if (op == Z8_HIL_SUB_CLEAN_FW) {
            hil_file_ctx_release(st);
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 1);
            if (!ctx) {
                st->file_err = Z8_HIL_ERR_ALLOC_FAIL;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            } else {
#ifdef V71R7_HOST_TEST
                if (g_hil_host_env && g_hil_host_env->card_remove_glob_fw) {
                    (void)g_hil_host_env->card_remove_glob_fw(drv, NULL);
                }
#else
                hil_remove_stale_fw_on_drive(ctx, 'A', NULL);
                hil_remove_stale_fw_on_drive(ctx, 'B', NULL);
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
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 1);
            if (!ctx) {
                st->file_err = Z8_HIL_ERR_ALLOC_FAIL;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
                __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
                return;
            }
            hil_build_card_path(ctx->tmp_path, drv, on_root, "HILSTAGE.TMP");
            hil_build_card_path(ctx->dst_path, drv, on_root, fname);
            ctx->stream_crc = 0u;
#ifdef V71R7_HOST_TEST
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
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 0);
            if (!ctx || st->file_state != Z8_HIL_FILE_STREAMING) {
                st->file_err = Z8_HIL_ERR_CARD_OPEN;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
                __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
                return;
            }
            __atomic_store_n(&st->file_state, Z8_HIL_FILE_COMMITTING, __ATOMIC_RELEASE);
#ifdef V71R7_HOST_TEST
            uint32_t wr = __atomic_load_n(&st->file_ring_wr, __ATOMIC_ACQUIRE);
            uint32_t rd = st->file_ring_rd;
            uint32_t avail = wr - rd;
            if (avail > 0u) {
                ctx->stream_crc = hil_crc32_step(ctx->stream_crc, ctx->ring + (rd & (Z8_HIL_RING_BYTES - 1u)), avail);
                st->file_ring_rd = wr;
                st->file_bytes_done = wr;
            }
            st->file_actual_crc32 = ctx->stream_crc;
            if (st->file_bytes_done != st->file_expected_bytes) {
                st->file_err = Z8_HIL_ERR_SIZE_MISMATCH;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            } else if (ctx->stream_crc != st->file_expected_crc32) {
                st->file_err = Z8_HIL_ERR_CRC_MISMATCH;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            } else {
                if (g_hil_host_env && g_hil_host_env->card_write_file) {
                    (void)g_hil_host_env->card_write_file(ctx->dst_path, ctx->ring, st->file_bytes_done);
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
            int ok = hil_drain_ring_to_fd(st, ctx, Z8_HIL_RING_BYTES);
            uint32_t cl = HIL_ROM_CARD_CLOSE(ctx->fd);
            ctx->fd = -1;
            if (ok && cl == 0u && st->file_bytes_done == st->file_expected_bytes &&
                ctx->stream_crc == st->file_expected_crc32) {
                st->file_bytes_done = 0u;
                ok = hil_verify_file_stream(st, ctx, ctx->tmp_path,
                                            st->file_expected_bytes, st->file_expected_crc32);
                if (ok) {
                    if (is_fw) {
                        hil_remove_stale_fw_on_drive(ctx, 'A', "HILSTAGE.TMP");
                        hil_remove_stale_fw_on_drive(ctx, 'B', "HILSTAGE.TMP");
                    }
                    (void)HIL_ROM_CARD_REMOVE(ctx->dst_path);
                    if (HIL_ROM_CARD_RENAME(ctx->tmp_path, ctx->dst_path) != 0u) {
                        ok = 0;
                        st->file_err = Z8_HIL_ERR_RENAME_FAIL;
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
            } else {
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            }
#endif
            __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
            return;
        }

        if (op == Z8_HIL_SUB_VERIFY_FW) {
            hil_file_ctx_release(st);
            Z8HilFileCtx *ctx = hil_file_ctx_get(st, 1);
            if (!ctx) {
                st->file_err = Z8_HIL_ERR_ALLOC_FAIL;
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
                __atomic_store_n(&st->file_ack_gen, rgen, __ATOMIC_RELEASE);
                return;
            }
            hil_build_card_path(ctx->dst_path, drv, 1, fname);
            __atomic_store_n(&st->file_state, Z8_HIL_FILE_VERIFYING, __ATOMIC_RELEASE);
            int ok = 0;
#ifdef V71R7_HOST_TEST
            if (g_hil_host_env && g_hil_host_env->card_read_file) {
                uint32_t got = 0u;
                if (g_hil_host_env->card_read_file(ctx->dst_path, ctx->io_buf, sizeof(ctx->io_buf), &got)) {
                    st->file_bytes_done = got;
                    st->file_actual_crc32 = hil_crc32_step(0u, ctx->io_buf, got);
                    ok = (got == st->file_expected_bytes && st->file_actual_crc32 == st->file_expected_crc32);
                    if (!ok) st->file_err = (got != st->file_expected_bytes) ? Z8_HIL_ERR_SIZE_MISMATCH : Z8_HIL_ERR_CRC_MISMATCH;
                } else {
                    st->file_err = Z8_HIL_ERR_CARD_OPEN;
                }
            }
            if (ok && g_hil_host_env && g_hil_host_env->card_remove_glob_fw) {
                (void)g_hil_host_env->card_remove_glob_fw(drv, fname);
            }
#else
            hil_remove_stale_fw_on_drive(ctx, drv, fname);
            hil_remove_stale_fw_on_drive(ctx, (drv == 'A') ? 'B' : 'A', NULL);
            ok = hil_verify_file_stream(st, ctx, ctx->dst_path,
                                        st->file_expected_bytes, st->file_expected_crc32);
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

    /* Cooperative background ring drain while streaming */
    if (st->file_state == Z8_HIL_FILE_STREAMING) {
        Z8HilFileCtx *ctx = hil_file_ctx_get(st, 0);
        if (ctx) {
#ifdef V71R7_HOST_TEST
            uint32_t wr = __atomic_load_n(&st->file_ring_wr, __ATOMIC_ACQUIRE);
            uint32_t rd = st->file_ring_rd;
            if (wr != rd) {
                uint32_t avail = wr - rd;
                ctx->stream_crc = hil_crc32_step(ctx->stream_crc,
                    ctx->ring + (rd & (Z8_HIL_RING_BYTES - 1u)), avail);
                __atomic_store_n(&st->file_ring_rd, wr, __ATOMIC_RELEASE);
                __atomic_store_n(&st->file_bytes_done, wr, __ATOMIC_RELEASE);
            }
#else
            if (!hil_drain_ring_to_fd(st, ctx, 32768u)) {
                hil_file_ctx_release(st);
                __atomic_store_n(&st->file_state, Z8_HIL_FILE_ERROR, __ATOMIC_RELEASE);
            }
#endif
        }
    }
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
 * 6. NF_PTP_OP_HIL_CTRL (Op 10) Handler (Runs on UI / PTP Worker, ZERO Card I/O!)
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

    const volatile Z8AiUiState *ui = hil_ai_ui();
    const volatile z8_faceprio_state_t *fp = hil_fp();
    out[22] = (ui->magic == Z8_AI_UI_STATE_MAGIC) ? (uint8_t)(ui->af_master_on ? 1u : 0u) : 0u;
    out[23] = (ui->magic == Z8_AI_UI_STATE_MAGIC) ? (uint8_t)ui->af_preset : 0u;
    out[24] = (fp->magic == Z8_FACEPRIO_STATE_MAGIC) ? (uint8_t)fp->mode : 0u;
    out[25] = (ui->magic == Z8_AI_UI_STATE_MAGIC) ? (uint8_t)(ui->fp_blue_box_on ? 1u : 0u) : 0u;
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

    const volatile z8_l2_ring_trace_t *l2 = hil_l2t();
    hil_wr32(out + 40u, (l2->hdr.magic == Z8_L2_TRACE_MAGIC) ? l2->hdr.state : 0u);
    hil_wr32(out + 44u, (l2->hdr.magic == Z8_L2_TRACE_MAGIC) ? l2->hdr.frames_written : 0u);

    const volatile Z8AfB1State *b1 = hil_b1();
    const volatile z8_aft1_ring_t *aft = hil_aft1_buf();
    uint32_t aft_ok = (b1->magic == Z8_AF_B1_MAGIC && aft->hdr.magic == Z8_AFT1_MAGIC) ? 1u : 0u;
    hil_wr32(out + 48u, aft_ok ? aft->hdr.state : 0u);
    hil_wr32(out + 52u, aft_ok ? aft->hdr.frames_written : 0u);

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

#include "sync.inc"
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

    if(subop==14u)return sy_control(st,pay,plen,out,count);
    /* Subop 0: Live Ping & Telemetry */
    if (subop == Z8_HIL_SUB_PING) {
        if (plen != 0u) return NF_PTP_ARGUMENT;
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    /* Subop 1: Virtual Key & Shutter Injection (20 B payload) */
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

    /* Subop 2: Instant AI AF & FacePrio Mode Switch (24 B payload) */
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

#ifdef V71R7_HOST_TEST
        if (flags & Z8_HIL_AIMODE_APPLY_AF) {
            g_hil_host_ai_ui.magic        = Z8_AI_UI_STATE_MAGIC;
            g_hil_host_ai_ui.af_master_on = af_master;
            g_hil_host_ai_ui.af_preset    = af_preset;
            g_hil_host_ai_ui.af_wave2_on  = wave2_on;
            g_hil_host_ai_ui.af_pol_feat_mask = pol_mask;
            g_hil_host_ai_ui.af_b1_feat_mask  = b1_mask;
            g_hil_host_pol.magic          = Z8_SUBJ_POLICY_MAGIC;
            g_hil_host_pol.enabled        = af_master;
            g_hil_host_b1.magic           = Z8_AF_B1_MAGIC;
            g_hil_host_b1.enabled         = af_master;
        }
        if (flags & Z8_HIL_AIMODE_APPLY_FP) {
            g_hil_host_fp.magic           = Z8_FACEPRIO_STATE_MAGIC;
            g_hil_host_fp.mode            = (fp_mode <= 3u) ? fp_mode : 0u;
            g_hil_host_ai_ui.magic        = Z8_AI_UI_STATE_MAGIC;
            g_hil_host_ai_ui.fp_blue_box_on = blue_box;
            g_hil_host_ai_ui.fp_sensitivity = sensitivity;
            g_hil_host_ai_ui.fp_multi_vip_policy = multi_vip;
            g_hil_host_ai_ui.enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON] = auto_learn;
        }
        (void)persist;
#else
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
#endif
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
                v2_r->reserved[0]        &= UINT32_C(0x0003FFE0); /* preserve POL_R0_DF_PERSIST */
            }
            volatile Z8AfB1State *b1_r = hil_b1();
            if (b1_r->magic == Z8_AF_B1_MAGIC) {
                b1_r->bias_gid           = -1;
                b1_r->bias_inited        = 0u;
                b1_r->filt_inited        = 0u;
                b1_r->filt_x_q8          = (int32_t)(0xFFu << 24);
                b1_r->filt_y_q8          = (int32_t)((0xFFu << 24) | (0xFFu << 16) | 0xFFu);
                b1_r->pol_coast_active   = 0u;
                b1_r->pol_pan_active     = 0u;
                b1_r->pol_coast_gid      = -1;
                b1_r->coast_start_us     = 0ULL;
                b1_r->coast_cache.valid  = 0u;
                b1_r->coast_cache.group_id = -1;
                b1_r->coast_cache.w      = 0;
                b1_r->wave2_mbox.seq     = 0u;
                b1_r->wave2_mbox.group_id= -1;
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
            {
#ifdef V71R7_HOST_TEST
                volatile z8_fp_a0_state_t *a0_r = (volatile z8_fp_a0_state_t *)g_hil_host_a0;
#else
                volatile z8_fp_a0_state_t *a0_r = (volatile z8_fp_a0_state_t *)(uintptr_t)Z8_FP_A0_STATE_VA;
#endif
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
        }
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    /* Subop 3: Live Zero-Flash DRAM Parameter Tuning (48 B payload) */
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
                if (fp_cfm >= 1u && fp_cfm <= 16u)    fp->confirm_frames   = fp_cfm;
                if (fp_hold >= 1u && fp_hold <= 240u) fp->hold_frames      = fp_hold;
            }
        }

        st->tune_generations += 1u;
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    /* Subop 4: Direct RAM Trace Arm / Disarm / Finalize (16 B payload) */
    if (subop == Z8_HIL_SUB_TRACE_CTRL) {
        if (plen != 16u) return NF_PTP_ARGUMENT;
        uint32_t action       = pay[0]; /* 0=disarm_both, 1=arm_l2, 2=arm_aft1, 3=arm_both */
        uint32_t mode         = pay[1]; /* 0=oneshot, 1=rolling */
        uint32_t wait_subj    = pay[2];
        uint32_t stride       = pay[3] ? pay[3] : 1u;
        uint32_t l2_max       = hil_rd16(pay + 4u);
        uint32_t aft1_max     = hil_rd16(pay + 6u);
        uint32_t shadow_only  = pay[8];

        volatile z8_l2_ring_trace_t *l2 = hil_l2t();
        volatile Z8AfB1State *b1 = hil_b1();
        if (action == 0u) {
#ifdef V71R7_HOST_TEST
            l2->hdr.armed = 0u;
            l2->hdr.state = Z8_L2T_STATE_STOPPED;
            z8_af_b1_disarm_trace(b1);
#else
            z8_l2_trace_disarm(l2);
            z8_l2_trace_finalize_crc(l2);
            z8_af_b1_disarm_trace(b1);
#endif
        } else {
            if (action == 1u || action == 3u) {
#ifdef V71R7_HOST_TEST
                l2->hdr.magic = Z8_L2_TRACE_MAGIC;
                l2->hdr.version = 1u;
                l2->hdr.mode = mode ? 1u : 0u;
                l2->hdr.wait_subject = wait_subj ? 1u : 0u;
                l2->hdr.stride = stride;
                l2->hdr.max_frames = (l2_max >= 1u && l2_max <= Z8_L2_TRACE_MAX_FRAMES) ? l2_max : Z8_L2_TRACE_MAX_FRAMES;
                l2->hdr.frames_written = 0u;
                l2->hdr.state = wait_subj ? Z8_L2T_STATE_ARMED_WAIT : Z8_L2T_STATE_RECORDING;
                l2->hdr.armed = 1u;
#else
                z8_l2_trace_arm(l2, mode, wait_subj, stride, l2_max);
#endif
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

    /* Subop 5: Start / Abort Automated UI / Firmware Update Sequencer (4 B payload) */
    if (subop == Z8_HIL_SUB_SEQ_START) {
        if (plen != 4u) return NF_PTP_ARGUMENT;
        uint32_t cmd = hil_rd32(pay);
        if (cmd > Z8_HIL_SEQ_FW_UPDATE) return NF_PTP_ARGUMENT;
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

    /* Subop 6: Begin Streaming Card File Upload (56 B payload) */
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

    /* Subop 7: Append Streaming File Chunk (8 B hdr + 1..992 B data) */
    if (subop == Z8_HIL_SUB_FILE_CHUNK) {
        if (plen < 9u || plen > 1000u) return NF_PTP_ARGUMENT;
        uint32_t offset    = hil_rd32(pay + 0u);
        uint32_t chunk_len = hil_rd32(pay + 4u);
        if (chunk_len == 0u || chunk_len != plen - 8u) return NF_PTP_ARGUMENT;
        if (__atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE) != Z8_HIL_FILE_STREAMING) {
            return NF_PTP_BUSY;
        }
        Z8HilFileCtx *ctx = hil_file_ctx_get(st, 0);
        if (!ctx) return NF_PTP_BUSY;

        uint32_t wr = st->file_ring_wr;
        uint32_t rd = __atomic_load_n(&st->file_ring_rd, __ATOMIC_ACQUIRE);
        if (offset == wr) {
            if ((wr - rd) + chunk_len > Z8_HIL_RING_BYTES) {
                return NF_PTP_BUSY; /* Ring full; host retries chunk in a few ms */
            }
            if (wr + chunk_len > st->file_expected_bytes) {
                return NF_PTP_ARGUMENT;
            }
            const uint8_t *src = pay + 8u;
            for (uint32_t i = 0u; i < chunk_len; ++i) {
                ctx->ring[(wr + i) & (Z8_HIL_RING_BYTES - 1u)] = src[i];
            }
            __atomic_store_n(&st->file_ring_wr, wr + chunk_len, __ATOMIC_RELEASE);
        } else if (offset + chunk_len != wr) {
            /* Reject non-idempotent out-of-order offset */
            return NF_PTP_ARGUMENT;
        }

        memset(out, 0, 16u);
        memcpy(out, "HILC", 4u);
        hil_wr32(out + 4u, st->file_ring_wr);
        hil_wr32(out + 8u, __atomic_load_n(&st->file_bytes_done, __ATOMIC_ACQUIRE));
        hil_wr32(out + 12u, __atomic_load_n(&st->file_state, __ATOMIC_ACQUIRE));
        *count = 16u;
        return NF_PTP_OK;
    }

    /* Subop 8: Commit & Readback-Verify Staged File (0 B payload) */
    if (subop == Z8_HIL_SUB_FILE_COMMIT) {
        if (plen != 0u) return NF_PTP_ARGUMENT;
        if (__atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&st->file_ack_gen, __ATOMIC_ACQUIRE)) {
            return NF_PTP_BUSY;
        }
        st->file_req_op = Z8_HIL_SUB_FILE_COMMIT;
        __atomic_store_n(&st->file_req_gen, st->file_req_gen + 1u, __ATOMIC_RELEASE);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    /* Subop 10: Clean Stale Z_8_*.BIN & HILSTAGE.TMP on Card (0 B payload) */
    if (subop == Z8_HIL_SUB_CLEAN_FW) {
        if (plen != 0u) return NF_PTP_ARGUMENT;
        if (__atomic_load_n(&st->file_req_gen, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&st->file_ack_gen, __ATOMIC_ACQUIRE)) {
            return NF_PTP_BUSY;
        }
        st->file_req_op = Z8_HIL_SUB_CLEAN_FW;
        __atomic_store_n(&st->file_state, Z8_HIL_FILE_CLEANING, __ATOMIC_RELEASE);
        __atomic_store_n(&st->file_req_gen, st->file_req_gen + 1u, __ATOMIC_RELEASE);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    /* Subop 11: Switch Nikon Photo / Video Subject Detection Setting (8 B payload) */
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
#ifdef V71R7_HOST_TEST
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
        st->reserved_7c = ((v_sd & 0xFFu) << 8u) | (p_sd & 0xFFu);
        hil_fill_ping_resp(st, out);
        *count = 96u;
        return NF_PTP_OK;
    }

    /* Subop 12: Switch Live Photo Config & Storage Target Hands-Free (8 B payload) */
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
#ifdef V71R7_HOST_TEST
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

    /* Subop 13: Live ARM CV Consumer Threshold Table & SubjectDb Admission Control */
    if (subop == Z8_HIL_SUB_CV_THRESH) {
        return z8_cv_thresh_ptp_handle(pay, plen, out, count);
    }

    *count = 0u;
    return NF_PTP_UNSUPPORTED;
}
