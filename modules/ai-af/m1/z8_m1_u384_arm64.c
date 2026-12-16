/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.50) ARM64 EL1 pb_fix37 — 4-Stage Safe Opt-In Diagnostic Harness
 * for M1_Unified_384 Mode B (30 Hz Full-Rate Unified Animal+Vehicle).
 *
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - ZERO .data / .bss / FP / SIMD / LL-SC
 *   - Opt-In Default-Off: zero-cost no-op without \FENESTRA\M1DIAG.REQ
 *   - Zero QDATA clobber in Stages 1..3 (and on any Stage 4 pre-check failure)
 *   - Independent monotonic microsecond timestamps (cntvct_el0 / cntfrq_el0)
 */
#include "z8_m1_u384_arm64.h"
#include "z8_ai_res_guard.h"

#ifndef Z8_M1_ARM64_HOST_TEST
#define M1_SAFE_BYPASS_VA         UINT64_C(0x0A1171B050)

extern void    *memcpy(void *dst, const void *src, size_t n);
extern void    *memset(void *dst, int c, size_t n);
extern int32_t  m1_rom_open(const char *path, uint32_t flags, uint32_t attr);
extern uint32_t m1_rom_close(int32_t fd);
extern uint32_t m1_rom_read(int32_t fd, void *dst, uint32_t n, uint32_t *got);
extern void     m1_rom_fw_clean(void *addr, uint32_t bytes);
extern int      m1_rom_civac(void *addr, uint32_t bytes);
extern void    *m1_rom_alloc(uint32_t bytes, uint32_t flags);
extern void     m1_rom_free(void *ptr);
extern uint32_t m1_rom_arm2dsp(uint32_t win, uint64_t arm_va, uint32_t *out_dsp);
extern void     pb_m1_orig_ani_parser(void *ctx);
extern void     pb_m1_orig_veh_parser(void *ctx);
#else
#include <string.h>
static Z8M1U384ArmState *g_host_st = (Z8M1U384ArmState *)0;
static const Z8M1Arm64HostOps *g_host_ops = (const Z8M1Arm64HostOps *)0;
static Z8AiHubState *g_host_hub = (Z8AiHubState *)0;
void pb_m1_set_host_env(Z8M1U384ArmState *st, const Z8M1Arm64HostOps *ops) {
    g_host_st = st;
    g_host_ops = ops;
}
void pb_m1_set_host_hub(struct z8_ai_hub_state *hub) {
    __atomic_store_n(&g_host_hub, hub, __ATOMIC_RELEASE);
}
#endif

static volatile Z8AiHubState *m1_get_hub(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (volatile Z8AiHubState *)__atomic_load_n(&g_host_hub, __ATOMIC_ACQUIRE);
#else
    return (volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
#endif
}

__attribute__((noinline))
static uint64_t m1_now_us(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (g_host_ops && g_host_ops->now_us) ? g_host_ops->now_us(g_host_ops->user) : 0u;
#else
    uint64_t cnt = 0u, frq = 0u;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0"
                     : "=r"(cnt), "=r"(frq));
    uint32_t f = (uint32_t)frq;
    if (f == 0u) f = 24000000u;
    uint64_t sec = cnt / (uint64_t)f;
    uint64_t rem = cnt % (uint64_t)f;
    return sec * UINT64_C(1000000) + (rem * UINT64_C(1000000)) / (uint64_t)f;
#endif
}

static uint32_t m1_delta_u32(uint64_t t1, uint64_t t0) {
    uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0u;
    return (dt > UINT64_C(0xFFFFFFFF)) ? 0xFFFFFFFFu : (uint32_t)dt;
}

static uint32_t m1_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len, int mask_hdr) {
    for (uint32_t i = 0u; i < len; ++i) {
        uint8_t b = (mask_hdr && i >= 0x10u && i < 0x14u) ? 0u : buf[i];
        crc ^= (uint32_t)b;
        for (uint32_t k = 0u; k < 8u; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc;
}

__attribute__((noinline))
static int m1_dram_ok(uint64_t p) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return p != 0u;
#else
    return (p >= UINT64_C(0x0A00000000) && p < UINT64_C(0x0A40000000));
#endif
}

__attribute__((noinline))
static void m1_cache_op(void *addr, uint32_t bytes, int is_civac) {
    if (!addr || !bytes) return;
#ifdef Z8_M1_ARM64_HOST_TEST
    if (g_host_ops) {
        if (is_civac && g_host_ops->dcache_civac) g_host_ops->dcache_civac(g_host_ops->user, addr, bytes);
        if (!is_civac && g_host_ops->fw_clean) g_host_ops->fw_clean(g_host_ops->user, addr, bytes);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#else
    uintptr_t s = is_civac ? ((uintptr_t)addr & ~(uintptr_t)63u) : (uintptr_t)addr;
    uintptr_t e = is_civac ? (((uintptr_t)addr + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u)
                           : ((uintptr_t)addr + (uintptr_t)bytes);
    uint8_t *cur = (uint8_t *)s;
    uintptr_t rem = e - s;
    while (rem > 0u) {
        uint32_t n = (rem > 0x80000u) ? 0x80000u : (uint32_t)rem;
        if (is_civac) (void)m1_rom_civac(cur, n);
        else m1_rom_fw_clean(cur, n);
        cur += n;
        rem -= n;
    }
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

__attribute__((noinline))
static int32_t m1_open_ab(const char *tmpl) {
    char p[32];
    uint32_t i = 0u;
    while (i < 31u && tmpl[i]) { p[i] = tmpl[i]; ++i; }
    p[i] = '\0';
    for (int d = 0; d < 2; ++d) {
        p[0] = (char)('A' + d);
#ifdef Z8_M1_ARM64_HOST_TEST
        int32_t fd = (g_host_ops && g_host_ops->card_open) ? g_host_ops->card_open(g_host_ops->user, p) : -1;
#else
        int32_t fd = m1_rom_open(p, 0u, 0x20u);
        if ((uint32_t)fd == 0x7FFF0000u) fd = -1;
#endif
        if (fd >= 0) return fd;
    }
    return -1;
}

static uint32_t m1_read_raw(int32_t fd, void *dst, uint32_t n, uint32_t *got) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (g_host_ops && g_host_ops->card_read) ? g_host_ops->card_read(g_host_ops->user, fd, dst, n, got) : 1u;
#else
    return m1_rom_read(fd, dst, n, got);
#endif
}

static void m1_close(int32_t fd) {
#ifdef Z8_M1_ARM64_HOST_TEST
    if (g_host_ops && g_host_ops->card_close) (void)g_host_ops->card_close(g_host_ops->user, fd);
#else
    (void)m1_rom_close(fd);
#endif
}

static void *m1_alloc(uint32_t bytes) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (g_host_ops && g_host_ops->heap_alloc) ? g_host_ops->heap_alloc(g_host_ops->user, bytes) : (void *)0;
#else
    return m1_rom_alloc(bytes, 0u);
#endif
}

static void m1_free(void *ptr) {
    if (!ptr) return;
#ifdef Z8_M1_ARM64_HOST_TEST
    if (g_host_ops && g_host_ops->heap_free) g_host_ops->heap_free(g_host_ops->user, ptr);
#else
    m1_rom_free(ptr);
#endif
}

__attribute__((noinline))
static int m1_arm_to_dsp32(uint64_t arm_va, uint32_t span, uint32_t *out_dsp) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (g_host_ops && g_host_ops->arm_to_dsp32) ? g_host_ops->arm_to_dsp32(g_host_ops->user, arm_va, span, out_dsp) : 0;
#else
    uint32_t ds = 0u, de = 0u;
    if (!m1_dram_ok(arm_va) || span < 64u) return 0;
    if (!m1_rom_arm2dsp(0x60u, arm_va, &ds) &&
        !m1_rom_arm2dsp(0x60u, arm_va + (uint64_t)(span - 64u), &de) &&
        ds >= 0x40000000u && de == ds + (span - 64u)) {
        *out_dsp = ds;
        return 1;
    }
    return 0;
#endif
}

__attribute__((noinline))
static Z8M1U384ArmState *m1_get_state(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    if (g_host_ops && g_host_ops->is_safe_bypass && g_host_ops->is_safe_bypass(g_host_ops->user))
        return (Z8M1U384ArmState *)0;
    Z8M1U384ArmState *st = g_host_st;
#else
    if (*(const volatile uint32_t *)(uintptr_t)M1_SAFE_BYPASS_VA != 0u)
        return (Z8M1U384ArmState *)0;
    Z8M1U384ArmState *st = (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA;
#endif
    if (st && (st->magic != Z8_M1_ARM_MAGIC || st->version != Z8_M1_ARM_VERSION)) {
        memset(st, 0, sizeof(Z8M1U384ArmState));
        st->version = Z8_M1_ARM_VERSION;
        st->magic   = Z8_M1_ARM_MAGIC;
    }
    return st;
}

static const volatile uint8_t *m1_get_mgr(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (g_host_ops && g_host_ops->get_mgr_base)
        ? (const volatile uint8_t *)g_host_ops->get_mgr_base(g_host_ops->user)
        : (const volatile uint8_t *)0;
#else
    return (const volatile uint8_t *)(uintptr_t)Z8_M1_CORE2_MGR_VA;
#endif
}

static uint64_t m1_get_dsp_pool(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (g_host_ops && g_host_ops->get_dsp_pool) ? g_host_ops->get_dsp_pool(g_host_ops->user) : 0u;
#else
    return *(const volatile uint64_t *)(uintptr_t)Z8_M1_DSP_POOL_PTR_VA;
#endif
}

static int m1_match_prefix(const char *s, const char *pfx) {
    while (*pfx) {
        if (*s++ != *pfx++) return 0;
    }
    return 1;
}

static int m1_is_sep(char c) {
    return (c == '\0' || c == '\n' || c == '\r' || c == ' ' || c == '\t' || c == ';' || c == ',');
}

/* Parse \FENESTRA\M1DIAG.REQ (<= 255 B ASCII):
 *   stage=1|2|3|4
 *   continuous=1   (optional, Stage 4 only)
 *   mode_a=1       (optional, Stage 4 continuous only)
 * Returns 1 if a valid stage (1..4) was parsed, 0 otherwise.
 */
__attribute__((noinline))
static int m1_parse_diag_req(Z8M1U384ArmState *st, uint32_t *out_stage, uint32_t *out_flags) {
    *out_stage = Z8_M1_STAGE_OFF;
    *out_flags = 0u;

    int32_t fd = m1_open_ab("A:\\FWEXT\\M1DIAG.REQ");
    if (fd < 0) {
        st->load_err = Z8_M1_LERR_DIAG_OFF;
        st->last_err = Z8_M1_LERR_DIAG_OFF;
        return 0;
    }
    st->req_parse_flags |= Z8_M1_RPARSE_FOUND;

    char buf[256];
    uint32_t got = 0u;
    memset(buf, 0, sizeof(buf));
    m1_cache_op(buf, 255u, 1);
    uint32_t rrc = m1_read_raw(fd, buf, 255u, &got);
    m1_cache_op(buf, 255u, 1);
    m1_close(fd);

    if (rrc || !got) {
        st->load_err = Z8_M1_LERR_BAD_REQ;
        st->last_err = Z8_M1_LERR_BAD_REQ;
        return 0;
    }
    if (got > 255u) got = 255u;
    buf[got] = '\0';

    uint32_t stage = Z8_M1_STAGE_OFF;
    uint32_t flags = 0u;
    uint32_t i = 0u;
    while (i < got) {
        while (i < got && m1_is_sep(buf[i])) ++i;
        if (i >= got) break;
        if (buf[i] == '#') {
            while (i < got && buf[i] != '\n' && buf[i] != '\r') ++i;
            continue;
        }
        uint32_t start = i;
        while (i < got && !m1_is_sep(buf[i])) ++i;
        buf[i] = '\0';
        const char *tok = buf + start;
        if (m1_match_prefix(tok, "stage=") && tok[6] >= '1' && tok[6] <= '4' && tok[7] == '\0') {
            stage = (uint32_t)(tok[6] - '0');
        } else if (m1_match_prefix(tok, "continuous=1") && tok[12] == '\0') {
            flags |= Z8_M1_DFLAG_CONTINUOUS;
        } else if (m1_match_prefix(tok, "mode_a=1") && tok[8] == '\0') {
            flags |= Z8_M1_DFLAG_MODE_A;
        }
        ++i;
    }

    if (stage < Z8_M1_STAGE_READ_CRC || stage > Z8_M1_STAGE_INFER) {
        st->load_err = Z8_M1_LERR_BAD_REQ;
        st->last_err = Z8_M1_LERR_BAD_REQ;
        return 0;
    }
    st->req_parse_flags |= Z8_M1_RPARSE_VALID;
    *out_stage = stage;
    *out_flags = flags;
    return 1;
}

/* Streaming read + header/payload CRC32 verification of M1U384.BIN.
 * When dst_copy == NULL (Stages 1..3 & Stage 4 pre-verify), ZERO bytes are
 * written to dsp_pool + 0xC70000.
 * When dst_copy != NULL (Stage 4 commit after Stage 1+2+img-IOMMU passed),
 * streams into dst_copy while re-verifying exact length & CRC32.
 */
__attribute__((noinline))
static uint32_t m1_stream_bundle(Z8M1U384ArmState *st, uint8_t *dst_copy,
                                 uint32_t *out_tot, uint32_t *out_pay_crc) {
    uint64_t t_start = m1_now_us();
    if (!dst_copy) {
        st->read_start_us = t_start;
        st->t_open_us = 0u;
        st->t_read_us = 0u;
        st->t_crc_us  = 0u;
        st->bytes_read = 0u;
    }

    int32_t fd = m1_open_ab("A:\\FWEXT\\M1U384.BIN");
    uint64_t t_after_open = m1_now_us();
    if (!dst_copy) st->t_open_us = m1_delta_u32(t_after_open, t_start);
    if (fd < 0) return Z8_M1_LERR_ABSENT;

    uint8_t *bounce = (uint8_t *)m1_alloc(65536u);
    if (!bounce) {
        m1_close(fd);
        return Z8_M1_LERR_NO_BOUNCE;
    }

    uint32_t err = Z8_M1_LERR_OK;
    uint32_t tot = 0u, pay_crc = 0u, copied = 0u;
    uint32_t pay_crc_acc = 0xFFFFFFFFu;
    uint64_t read_us_acc = 0u, crc_us_acc = 0u;

    while (!copied || copied < tot) {
        uint32_t want = copied ? (tot - copied) : 65536u;
        if (want > 65536u) want = 65536u;
        uint32_t got = 0u;

        m1_cache_op(bounce, want, 1);
        uint64_t tr0 = m1_now_us();
        uint32_t rrc = m1_read_raw(fd, bounce, want, &got);
        uint64_t tr1 = m1_now_us();
        m1_cache_op(bounce, want, 1);
        read_us_acc += (tr1 >= tr0) ? (tr1 - tr0) : 0u;

        if (rrc || !got || (!copied && got < Z8_M1_HDR_BYTES)) {
            err = Z8_M1_LERR_READ_IO;
            break;
        }
        if (!copied) {
            const uint32_t *h = (const uint32_t *)bounce;
            tot     = h[3];
            pay_crc = h[5];
            if (h[0] != Z8_M1_BUNDLE_MAGIC || h[1] != 1u || h[2] != Z8_M1_HDR_BYTES ||
                tot <= Z8_M1_HDR_BYTES || tot > Z8_M1_QDATA_BUDGET_BYTES || h[6] != Z8_M1_NUM_REGS) {
                err = Z8_M1_LERR_BAD_HDR;
                break;
            }
            uint64_t tc0 = m1_now_us();
            uint32_t hcrc = ~m1_crc32_update(0xFFFFFFFFu, bounce, Z8_M1_HDR_BYTES, 1);
            uint64_t tc1 = m1_now_us();
            crc_us_acc += (tc1 >= tc0) ? (tc1 - tc0) : 0u;
            if (hcrc != h[4]) {
                err = Z8_M1_LERR_HDR_CRC;
                break;
            }
            if (got > tot) got = tot;
            if (got > Z8_M1_HDR_BYTES) {
                uint64_t tp0 = m1_now_us();
                pay_crc_acc = m1_crc32_update(pay_crc_acc, bounce + Z8_M1_HDR_BYTES,
                                              got - Z8_M1_HDR_BYTES, 0);
                uint64_t tp1 = m1_now_us();
                crc_us_acc += (tp1 >= tp0) ? (tp1 - tp0) : 0u;
            }
        } else {
            if (got > tot - copied) got = tot - copied;
            uint64_t tp0 = m1_now_us();
            pay_crc_acc = m1_crc32_update(pay_crc_acc, bounce, got, 0);
            uint64_t tp1 = m1_now_us();
            crc_us_acc += (tp1 >= tp0) ? (tp1 - tp0) : 0u;
        }

        if (dst_copy) {
            st->qdata_clobbered = 1u;
            memcpy(dst_copy + copied, bounce, got);
        }
        copied += got;
        if (!dst_copy) st->bytes_read = copied;
    }

    if (!err && (~pay_crc_acc != pay_crc)) {
        err = Z8_M1_LERR_PAYLOAD_CRC;
    }

    if (!dst_copy) {
        st->t_read_us    = (read_us_acc > UINT64_C(0xFFFFFFFF)) ? 0xFFFFFFFFu : (uint32_t)read_us_acc;
        st->t_crc_us     = (crc_us_acc > UINT64_C(0xFFFFFFFF)) ? 0xFFFFFFFFu : (uint32_t)crc_us_acc;
        st->read_done_us = m1_now_us();
    }

    m1_close(fd);
    m1_free(bounce);

    if (!err) {
        *out_tot     = tot;
        *out_pay_crc = pay_crc;
    }
    return err;
}

/* One-time post-Slot-29 diagnostic bootstrap (invoked from pb_m1_on_submit).
 * Never touches dsp_pool + 0xC70000 unless stage=4 AND Stage 1+2+img-IOMMU pass.
 */
__attribute__((noinline))
static void m1_run_diag_bootstrap(Z8M1U384ArmState *st, uint64_t orig_in, uint64_t orig_out) {
    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    uint32_t boot_slot3_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &boot_slot3_epoch)) {
        /* Loader quiescing/active or M1 quarantined: defer bootstrap cleanly without clobbering QDATA */
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        return;
    }
    uint32_t boot_m1_epoch = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);

    st->load_attempted = 1u;
    st->active = st->rt_inited = 0u;

    /* 1. Opt-In Default-Off: require explicit \FENESTRA\M1DIAG.REQ with stage=1..4 */
    uint32_t stage_req = Z8_M1_STAGE_OFF;
    uint32_t dflags = 0u;
    if (!m1_parse_diag_req(st, &stage_req, &dflags)) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    st->diag_stage_req = stage_req;
    st->diag_flags     = dflags;
    st->mode_a_alt     = (dflags & Z8_M1_DFLAG_MODE_A) ? 1u : 0u;

    /* 2. SAFE.FLAG always overrides even when M1DIAG.REQ is present */
    int32_t sfd = m1_open_ab("A:\\SAFE.FLAG");
    if (sfd < 0) sfd = m1_open_ab("A:\\FWEXT\\SAFE.FLAG");
    if (sfd >= 0) {
        m1_close(sfd);
        st->req_parse_flags |= Z8_M1_RPARSE_SAFE_FLAG;
        st->safe_skips++;
        st->load_err = Z8_M1_LERR_SAFE_FLAG;
        st->last_err = Z8_M1_LERR_SAFE_FLAG;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 3. Stage 1: Streaming Read + Header/Payload CRC32 Verify ONLY (0 B QDATA write) */
    uint32_t tot = 0u, pay_crc = 0u;
    uint32_t err = m1_stream_bundle(st, (uint8_t *)0, &tot, &pay_crc);
    if (err != Z8_M1_LERR_OK) {
        st->load_err = err;
        st->last_err = err;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    st->bundle_bytes  = tot;
    st->bundle_crc32  = pay_crc;
    st->stage_reached = Z8_M1_STAGE_READ_CRC;

    if (stage_req == Z8_M1_STAGE_READ_CRC) {
        st->load_err   = Z8_M1_LERR_OK;
        st->last_err   = Z8_M1_LERR_OK;
        st->stage_done = 1u;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 4. Stage 2: IOMMU / Address Mapping Check ONLY (0 B QDATA write) */
    uint64_t pool_base = m1_get_dsp_pool();
    if (!m1_dram_ok(pool_base)) {
        st->load_err = Z8_M1_LERR_BAD_POOL;
        st->last_err = Z8_M1_LERR_BAD_POOL;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    uint64_t dst_va = pool_base + Z8_M1_QDATA_SLOT31_32_OFF;
    uint32_t b_dsp = 0u, s_dsp = 0u;
    if (!m1_arm_to_dsp32(dst_va, tot, &b_dsp) ||
        !m1_arm_to_dsp32((uint64_t)(uintptr_t)st, (uint32_t)sizeof(Z8M1U384ArmState), &s_dsp)) {
        st->load_err = Z8_M1_LERR_IOMMU;
        st->last_err = Z8_M1_LERR_IOMMU;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    st->bundle_arm_va = dst_va;
    st->bundle_dsp_va = b_dsp;
    st->state_dsp_va  = s_dsp;
    st->stage_reached = Z8_M1_STAGE_IOMMU;

    if (stage_req == Z8_M1_STAGE_IOMMU) {
        st->load_err   = Z8_M1_LERR_OK;
        st->last_err   = Z8_M1_LERR_OK;
        st->stage_done = 1u;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 5. Stage 3: Isolated Slot 36 PING ONLY (0 B QDATA write) */
    if (stage_req == Z8_M1_STAGE_PING) {
        st->load_err = Z8_M1_LERR_OK;
        st->last_err = Z8_M1_LERR_OK;
        st->active   = 1u; /* Disarmed immediately after 1 PING submit */
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 6. Stage 4: Controlled Single-Frame Inference (pre-check input image IOMMU before QDATA write) */
    uint32_t img_dsp = 0u;
    if (!m1_dram_ok(orig_in) || !m1_dram_ok(orig_out) ||
        !m1_arm_to_dsp32(*(const volatile uint64_t *)(uintptr_t)orig_in, 3u * 256u * 384u, &img_dsp)) {
        st->load_err = Z8_M1_LERR_BAD_IMG_IOMMU;
        st->last_err = Z8_M1_LERR_BAD_IMG_IOMMU;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* Re-verify Loader quiesce / Slot 29 epoch before touching live QDATA */
    if (!z8_ai_rg_epoch_fresh(hub, boot_slot3_epoch) ||
        __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != boot_m1_epoch ||
        z8_ai_rg_m1_is_quarantined(rg)) {
        st->load_attempted = 0u;
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* Commit verified bundle into dsp_pool + 0xC70000 with second-pass CRC check */
    uint8_t *dst = (uint8_t *)(uintptr_t)dst_va;
    uint32_t tot2 = 0u, crc2 = 0u;
    err = m1_stream_bundle(st, dst, &tot2, &crc2);
    if (err != Z8_M1_LERR_OK || tot2 != tot || crc2 != pay_crc) {
        uint32_t cerr = (err != Z8_M1_LERR_OK) ? err : Z8_M1_LERR_PAYLOAD_CRC;
        if (st->qdata_clobbered) {
            *(volatile uint32_t *)dst = 0u;
            m1_cache_op(dst, 64u, 0);
            /* Stock QDATA is no longer intact: route to safe 0-box Slot 36 PING bypass */
            st->safe_bypass_ping = 1u;
        }
        st->stage_done = 1u;
        st->load_err   = cerr;
        st->last_err   = cerr;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    m1_cache_op(dst, tot, 0);
    st->load_err = Z8_M1_LERR_OK;
    st->last_err = Z8_M1_LERR_OK;
    st->active   = 1u;
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
}

void pb_m1_on_submit(void *req_ptr) {
    Z8M1U384ArmState *st = req_ptr ? m1_get_state() : (Z8M1U384ArmState *)0;
    if (!st) return;

    volatile uint8_t *rq = (volatile uint8_t *)req_ptr;
    uint32_t slot_id = *(const volatile uint32_t *)(rq + 0x08u);
    if (slot_id != 31u && slot_id != 32u) return;

    uint64_t orig_in  = *(const volatile uint64_t *)(rq + 0x10u);
    uint64_t orig_out = *(const volatile uint64_t *)(rq + 0x18u);

    if (st->slot29_done && !st->load_attempted) {
        m1_run_diag_bootstrap(st, orig_in, orig_out);
    }

    /* Fast path: default-off or Stage 1/2/3 disarmed -> 100% stock Slot 31/32 */
    if (!st->active && !st->safe_bypass_ping) return;

    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();

    /* Stage 3 Quarantine: refuse to reuse st->req/st->resp while quarantined */
    if (z8_ai_rg_m1_is_quarantined(rg)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        return;
    }

    /* Overlapping submit while prior Slot 36 is still inflight -> enter quarantine! */
    uint32_t prev_orig = __atomic_load_n(&st->inflight_orig_slot, __ATOMIC_ACQUIRE);
    uint32_t prev_seq  = __atomic_load_n(&rg->m1_inflight_seq, __ATOMIC_ACQUIRE);
    if (prev_orig != 0u || prev_seq != 0u) {
        z8_ai_rg_m1_enter_quarantine(hub, rg, (prev_seq != 0u) ? prev_seq : st->seq, 1);
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        return;
    }

    /* Stage 1+2 Unified Core 2 lease (held until pb_m1_on_complete or Slot 29 reset) */
    uint32_t submit_slot3_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &submit_slot3_epoch)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        return;
    }

    /* Determine whether this Slot 36 dispatch is a safe PING or real inference */
    int is_ping = 0;
    if (st->safe_bypass_ping || st->diag_stage_req == Z8_M1_STAGE_PING) {
        is_ping = 1;
    } else if (st->mode_a_alt && slot_id == 32u && st->mode_a_cached_veh) {
        is_ping = 1;
    }

    uint32_t img_dsp = 0u;
    if (!is_ping) {
        if (!m1_dram_ok(orig_in) || !m1_dram_ok(orig_out) ||
            !m1_arm_to_dsp32(*(const volatile uint64_t *)(uintptr_t)orig_in, 3u * 256u * 384u, &img_dsp)) {
            if (st->qdata_clobbered) {
                /* Cannot fall back to clobbered stock Slot 31/32: send safe 0-box PING */
                is_ping = 1;
                st->safe_bypass_ping = 1u;
                st->active = 0u;
                st->stage_done = 1u;
                st->last_err = Z8_M1_LERR_BAD_IMG_IOMMU;
            } else {
                z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
                return;
            }
        }
    }

    uint32_t next_seq = st->seq + 1u;
    if (next_seq == 0u) next_seq = 1u;
    st->seq = next_seq;
    uint32_t cur_m1_epoch = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_inflight_epoch, cur_m1_epoch, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_inflight_seq, next_seq, __ATOMIC_SEQ_CST);

    __atomic_store_n(&st->inflight_orig_slot, slot_id, __ATOMIC_RELEASE);
    st->inflight_orig_in_param  = orig_in;
    st->inflight_orig_out_param = orig_out;
    st->inflight_req_va         = (uint64_t)(uintptr_t)req_ptr;

    Z8M1U384ModeBReq *mreq = &st->req;
    memset(mreq, 0, sizeof(Z8M1U384ModeBReq));
    mreq->magic              = Z8_M1_REQ_MAGIC;
    mreq->version            = Z8_M1_ABI_VERSION;
    mreq->seq                = next_seq;
    mreq->flags              = Z8_M1_REQ_FLAG_CHECK_VTABLE |
                               (is_ping ? Z8_M1_REQ_FLAG_PING
                                        : (st->rt_inited ? 0u : Z8_M1_REQ_FLAG_INIT_RT));
    mreq->in_img_dsp_va      = img_dsp;
    mreq->bundle_dsp_va      = is_ping ? 0u : st->bundle_dsp_va;
    mreq->bundle_bytes       = is_ping ? 0u : st->bundle_bytes;
    mreq->runtime_obj_dsp_va = st->state_dsp_va + 0x300u;

    /* Stage 3 disarms immediately after dispatching its 1 isolated PING */
    if (st->diag_stage_req == Z8_M1_STAGE_PING) {
        st->active     = 0u;
        st->stage_done = 1u;
    }

    uint64_t now = m1_now_us();
    if (st->slot36_submits == 0u) st->first_submit_us = now;
    st->last_submit_us = now;
    st->slot36_submits++;

    m1_cache_op(&st->req, (uint32_t)(sizeof(Z8M1U384ModeBReq) + sizeof(Z8M1U384ModeBResp)), 1);

    *(volatile uint32_t *)(rq + 0x08u) = Z8_M1_CORE2_SLOT_ID;
    *(volatile uint64_t *)(rq + 0x10u) = (uint64_t)(st->state_dsp_va + 0x100u);
    *(volatile uint64_t *)(rq + 0x18u) = (uint64_t)(st->state_dsp_va + 0x140u);
}

__attribute__((noinline))
static void m1_write_out_param(uint64_t out_param_va, uint16_t det_cnt, const Z8Elf2OutBox *boxes) {
    if (!m1_dram_ok(out_param_va)) return;
    if (det_cnt > 16u) det_cnt = 16u;
    volatile uint8_t *op = (volatile uint8_t *)(uintptr_t)out_param_va;
    *(volatile uint16_t *)(op + 0x00u) = det_cnt;
    uint64_t buf = *(const volatile uint64_t *)(op + 0x08u);
    if (m1_dram_ok(buf) && det_cnt) memcpy((void *)(uintptr_t)buf, boxes, (size_t)det_cnt * 12u);
}

uint32_t pb_m1_on_complete(uint32_t cb_code, void *req_ptr) {
    (void)cb_code;
    if (!req_ptr) return 0u;
    volatile uint8_t *rq = (volatile uint8_t *)req_ptr;
    uint32_t slot_id = *(const volatile uint32_t *)(rq + 0x08u);
    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    Z8M1U384ArmState *st = m1_get_state();
    if (!st) {
        /* Safe bypass active (e.g. standby quiesce): still drain M1 lease if Slot 29/36 completes */
        if (slot_id == 29u) {
            uint32_t dsp_st_s = *(const volatile uint32_t *)(rq + 0x30u);
            if (!dsp_st_s) z8_ai_rg_on_core2_slot29_reset(hub);
        } else if (slot_id == Z8_M1_CORE2_SLOT_ID) {
            __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);
            z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        }
        return slot_id;
    }

    uint32_t dsp_st = *(const volatile uint32_t *)(rq + 0x30u);
    if (slot_id == 29u) {
        if (!dsp_st) {
            st->slot29_done       = 1u;
            st->load_attempted    = 0u;
            st->active            = 0u;
            st->rt_inited         = 0u;
            st->dual_fresh        = 0u;
            st->mode_a_cached_veh = 0u;
            st->diag_stage_req    = 0u;
            st->diag_flags        = 0u;
            st->stage_reached     = 0u;
            st->stage_done        = 0u;
            st->qdata_clobbered   = 0u;
            st->safe_bypass_ping  = 0u;
            st->req_parse_flags   = 0u;
            __atomic_store_n(&st->inflight_orig_slot, 0u, __ATOMIC_RELEASE);
            st->consec_err        = 0u;
            /* Coordinate Core 2 reset across M1 + Slot 35 + Resource Guard */
            z8_ai_rg_on_core2_slot29_reset(hub);
        }
        return 29u;
    }
    if (slot_id != Z8_M1_CORE2_SLOT_ID) return slot_id;

    uint32_t orig_slot = __atomic_load_n(&st->inflight_orig_slot, __ATOMIC_ACQUIRE);
    uint64_t orig_out  = st->inflight_orig_out_param;
    if (orig_slot == 31u || orig_slot == 32u) {
        *(volatile uint32_t *)(rq + 0x08u) = orig_slot;
        *(volatile uint64_t *)(rq + 0x10u) = st->inflight_orig_in_param;
        *(volatile uint64_t *)(rq + 0x18u) = orig_out;
    }

    m1_cache_op(&st->resp, (uint32_t)sizeof(Z8M1U384ModeBResp), 1);
    Z8_CONC_INJECT(Z8_CONC_PT_M1_BEFORE_COMPLETE_PUB, st->resp.seq, st->seq);

    /* Stage 3 Quarantine Drain: late completion for quarantined Slot 36 request */
    if (z8_ai_rg_m1_is_quarantined(rg)) {
        uint32_t q_seq = __atomic_load_n(&rg->m1_quarantine_seq, __ATOMIC_ACQUIRE);
        uint32_t sc = __atomic_load_n(&rg->stale_cb_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_cb_dropped, sc + 1u, __ATOMIC_RELAXED);
        st->dual_fresh = 0u;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        if (q_seq == 0u || st->resp.seq == q_seq) {
            __atomic_store_n(&st->inflight_orig_slot, 0u, __ATOMIC_RELEASE);
            z8_ai_rg_m1_clear_quarantine(hub, rg, 1);
        }
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 4 Generation & Epoch Validation before publishing ANY boxes */
    uint32_t exp_seq = __atomic_load_n(&rg->m1_inflight_seq, __ATOMIC_ACQUIRE);
    uint32_t exp_ep  = __atomic_load_n(&rg->m1_inflight_epoch, __ATOMIC_ACQUIRE);
    uint32_t cur_ep  = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    int seq_ok = (st->resp.seq == st->seq) && (exp_seq == 0u || st->resp.seq == exp_seq);
    int ep_ok  = (cur_ep == exp_ep);

    __atomic_store_n(&st->inflight_orig_slot, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);

    uint64_t now = m1_now_us();
    if (st->slot36_completes == 0u) st->first_complete_us = now;
    st->last_complete_us = now;
    st->slot36_completes++;

    st->dual_fresh = 0u;

    if (!seq_ok || !ep_ok) {
        uint32_t sd = __atomic_load_n(&rg->stale_result_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
        st->last_err = Z8_M1_LERR_STALE_SEQ;
        st->frames_err++;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 3: Isolated PING completion */
    if (st->diag_stage_req == Z8_M1_STAGE_PING) {
        st->ping_elapsed_us = m1_delta_u32(now, st->last_submit_us);
        st->ping_resp_magic = st->resp.magic;
        st->last_status     = st->resp.status;
        st->last_neupro_rc  = st->resp.neupro_rc;
        st->last_step_stage = st->resp.step_stage;
        if (!dsp_st && st->resp.magic == Z8_M1_RESP_MAGIC && !st->resp.status) {
            st->ping_rc       = 0u;
            st->stage_reached = Z8_M1_STAGE_PING;
            st->frames_ok++;
        } else {
            uint32_t prc = dsp_st ? dsp_st
                         : (st->resp.magic != Z8_M1_RESP_MAGIC) ? Z8_M1_LERR_BAD_RESP
                         : st->resp.status;
            st->ping_rc  = prc;
            st->last_err = prc;
            st->frames_err++;
        }
        st->active     = 0u;
        st->stage_done = 1u;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 4 safe 0-box PING bypass (after disarm or failure): preserve first failure telemetry */
    if (st->safe_bypass_ping) {
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 4 active inference / Mode A PING */
    st->last_status     = st->resp.status;
    st->last_neupro_rc  = st->resp.neupro_rc;
    st->last_step_stage = st->resp.step_stage;

    if (!dsp_st && st->resp.magic == Z8_M1_RESP_MAGIC && !st->resp.status) {
        st->consec_err = 0u;
        st->frames_ok++;
        if (st->req.flags & Z8_M1_REQ_FLAG_PING) {
            m1_write_out_param(orig_out, (uint16_t)st->last_veh_cnt, st->resp.dual.veh_boxes);
        } else {
            st->rt_inited = st->mode_a_cached_veh = 1u;
            st->stage_reached = Z8_M1_STAGE_INFER;
            uint16_t ac = st->resp.dual.ani_det_count;
            uint16_t vc = st->resp.dual.veh_det_count;
            st->last_ani_cnt = (ac > 16u) ? 16u : ac;
            st->last_veh_cnt = (vc > 16u) ? 16u : vc;
            const volatile uint8_t *mgr = m1_get_mgr();
            m1_write_out_param((orig_slot == 31u) ? orig_out : (mgr ? *(const volatile uint64_t *)(mgr + 1040u) : 0u),
                               (uint16_t)st->last_ani_cnt, st->resp.dual.ani_boxes);
            m1_write_out_param((orig_slot == 32u) ? orig_out : (mgr ? *(const volatile uint64_t *)(mgr + 1496u) : 0u),
                               (uint16_t)st->last_veh_cnt, st->resp.dual.veh_boxes);
            st->dual_fresh = st->mode_a_alt ? 0u : 1u;

            /* Controlled single-frame mode: disarm into safe 0-box PING bypass unless continuous=1 */
            if (!(st->diag_flags & Z8_M1_DFLAG_CONTINUOUS)) {
                st->active           = 0u;
                st->stage_done       = 1u;
                st->safe_bypass_ping = 1u;
            }
        }
    } else {
        uint32_t err = dsp_st ? dsp_st
                     : (st->resp.magic != Z8_M1_RESP_MAGIC) ? Z8_M1_LERR_BAD_RESP
                     : st->resp.status;
        st->last_err = err;
        st->frames_err++;
        st->consec_err++;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);

        /* Immediately disarm on first-frame / single-frame failure, or >=2 consecutive errors in continuous mode */
        if (!st->rt_inited || !(st->diag_flags & Z8_M1_DFLAG_CONTINUOUS) || st->consec_err >= 2u) {
            st->active           = 0u;
            st->stage_done       = 1u;
            st->safe_bypass_ping = 1u;
        }
    }
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
    return Z8_M1_CORE2_SLOT_ID;
}

void pb_m1_mirror_sibling(uint32_t is_ani_primary, void *sibling_ctx, uint8_t *det_flags, uint32_t flag_val) {
    Z8M1U384ArmState *st = (sibling_ctx && det_flags) ? m1_get_state() : (Z8M1U384ArmState *)0;
    const volatile uint8_t *mgr = (st && st->dual_fresh) ? m1_get_mgr() : (const volatile uint8_t *)0;
    if (!mgr) return;

    uint32_t rdy_off = is_ani_primary ? 1464u : 1008u;
    uint32_t op_off  = is_ani_primary ? 1496u : 1040u;
    if (*(const volatile uint32_t *)(mgr + rdy_off) != 1u ||
        !m1_dram_ok(*(const volatile uint64_t *)(mgr + op_off))) return;

#ifdef Z8_M1_ARM64_HOST_TEST
    if (g_host_ops) {
        if (is_ani_primary && g_host_ops->veh_parser) g_host_ops->veh_parser(g_host_ops->user, sibling_ctx);
        if (!is_ani_primary && g_host_ops->ani_parser) g_host_ops->ani_parser(g_host_ops->user, sibling_ctx);
    }
#else
    if (is_ani_primary) pb_m1_orig_veh_parser(sibling_ctx);
    else pb_m1_orig_ani_parser(sibling_ctx);
#endif
    det_flags[is_ani_primary ? 3u : 2u] = (uint8_t)flag_val;
    st->dual_mirrors++;
    st->dual_fresh = 0u;
}
