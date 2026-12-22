/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C 3.11 Pure-EL1 USB PTP Debug & Bulk Responder.
 *
 * Hard invariants:
 *   - 0 FP / 0 SIMD / 0 Q-spills (-mgeneral-regs-only -mstrict-align)
 *   - 0 writable .data / .bss globals
 *   - 0 tlbi / at / eret / ttbr
 *   - Arbitrary raw RAM write (RTOS_MONITOR subop 3), AT translate, Linux bridge,
 *     and RTOS shell/call are ALWAYS rejected.
 *   - 0 bytes allocated under No-Card / SAFE.FLAG Safe Bypass.
 */
#include "z8_nf_ptp.h"
#include "z8_nf_shared.h"
#ifndef Z8_USB_DEBUG_HOST_TEST
#include "fx_registry.h"
#endif
#ifndef Z8_USB_DEBUG_READ_ONLY
#include "z8_hil_ctrl.h"
#endif
#ifdef Z8_USB_DEBUG_HOST_TEST
#include <string.h>
#else
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int   memcmp(const void *a, const void *b, size_t n);
#endif

#ifndef Z8_USB_DEBUG_HOST_TEST
#define FN(addr, type) ((type)(uintptr_t)UINT64_C(addr))
#define ROM_HEAP_ALLOC          FN(0x40d2c408, void *(*)(uint32_t, uint32_t))
#define ROM_HEAP_FREE           FN(0x40d2c448, void (*)(void *))
#define ROM_PTP_PAYLOAD         FN(0x407defe4, uint8_t *(*)(void))
#define ROM_PTP_CAPACITY        FN(0x407df020, uint32_t (*)(void))
#define ROM_PTP_INCOMING        FN(0x407df0c8, const uint8_t *(*)(void))
#define ROM_PTP_RESPONSE        FN(0x407df0d4, void (*)(const uint8_t *, uint32_t, uint32_t, const void *, uint32_t))
#define ROM_PTP_SEND            FN(0x407df3c4, uint32_t (*)(const uint8_t *, const uint8_t *, uint32_t, uint32_t))
#define ROM_PTP_SESSION_PTR     ((const volatile uint32_t *)(uintptr_t)UINT64_C(0xa047ce474))
#define ROM_PTP_OPERATIONS_PTR  ((const uint8_t *)(uintptr_t)UINT64_C(0xa047cecd8))
#define ROM_PTP_OPERATIONS_CAP  0x200u
#define ROM_BUILD_ID_PTR        ((const volatile uint32_t *)(uintptr_t)UINT64_C(0x401fe060))

extern const Z8NfPtpDescriptor *z8_nf_ptp_original_lookup(uint32_t opcode);
extern void                     z8_nf_ptp_original_session(uint32_t session);
extern uint32_t                 z8_nf_ptp_original_operations(uint8_t *out, uint32_t capacity,
                                                              const uint8_t *operations);
#else
static Z8NfPtpHostReadFn g_host_reader = NULL;
static uint32_t          g_host_build_id = UINT32_C(0x01031200);
static int               g_host_active = 1;

void z8_nf_ptp_host_set_hooks(Z8NfPtpHostReadFn reader, uint32_t build_id, int active) {
    g_host_reader = reader;
    g_host_build_id = build_id;
    g_host_active = active;
}
#endif

/* ============================================================================
 * 1. Pure Little-Endian & IEEE CRC32 Helpers
 * ============================================================================ */
uint32_t z8_nf_ptp_get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

uint64_t z8_nf_ptp_get64(const uint8_t *p) {
    return (uint64_t)z8_nf_ptp_get32(p) | ((uint64_t)z8_nf_ptp_get32(p + 4u) << 32u);
}

void z8_nf_ptp_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8u);
    p[2] = (uint8_t)(v >> 16u);
    p[3] = (uint8_t)(v >> 24u);
}

void z8_nf_ptp_put64(uint8_t *p, uint64_t v) {
    z8_nf_ptp_put32(p, (uint32_t)v);
    z8_nf_ptp_put32(p + 4u, (uint32_t)(v >> 32u));
}

uint32_t z8_nf_ptp_crc32(const uint8_t *p, uint32_t bytes) {
    uint32_t c = UINT32_MAX;
    for (uint32_t i = 0u; i < bytes; ++i) {
        uint8_t bval = (i >= 28u && i < 32u) ? 0u : p[i];
        c ^= (uint32_t)bval;
        for (uint32_t b = 0u; b < 8u; ++b) {
            c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xedb88320));
        }
    }
    return ~c;
}

static void copy_cstr(uint8_t *out, const char *text, uint32_t cap) {
    if (!text || !cap) return;
    for (uint32_t i = 0u; i + 1u < cap && text[i]; ++i) {
        out[i] = (uint8_t)text[i];
    }
}

/* ============================================================================
 * 2. Strict Read-Only Address Bounds & Build Identity Tags (pure .rodata)
 * ============================================================================ */
static const uint8_t k_tag_app[32] = {
    'Z','8','-','E','x','t','e','n','d','e','d','-','P','u','r','e',
    '-','E','L','1','-','U','S','B','-','H','I','L',0x00,0x00,0x01,0x00
};
static const uint8_t k_tag_target[32] = {
    'Z','8','-','C','3','1','1','-','U','S','B','-','D','i','a','g',
    '-','H','I','L','-','F','a','u','l','t','B','B',0x00,0x00,0x03,0x11
};
static const uint8_t k_tag_build[32] = {
    'z','8','-','e','x','t','e','n','d','e','d','-','G','P','L','3',
    '-','P','u','r','e','E','L','1','-','D','I','A','G',0x00,0x01,0x00
};

int z8_nf_ptp_read_allowed(uint64_t address, uint32_t count) {
    if (count == 0u || count > NF_PTP_READ_MAX) return 0;
    /* Z8 1 GiB main DRAM: 0xA00000000 .. 0xA40000000 */
    if (address >= UINT64_C(0xA00000000) &&
        (uint64_t)count <= UINT64_C(0x40000000) &&
        address <= UINT64_C(0xA40000000) - (uint64_t)count) {
        return 1;
    }
    /* Z8 MAIN ROM image: 0x40000000 .. 0x50000000 */
    if (address >= UINT64_C(0x40000000) &&
        (uint64_t)count <= UINT64_C(0x10000000) &&
        address <= UINT64_C(0x50000000) - (uint64_t)count) {
        return 1;
    }
    return 0;
}

int z8_nf_ptp_read_allowed_bulk(uint64_t address, uint32_t count) {
    if (count == 0u || count > NF_PTP_BULK_MAX) return 0;
    if (address >= UINT64_C(0xA00000000) &&
        (uint64_t)count <= UINT64_C(0x40000000) &&
        address <= UINT64_C(0xA40000000) - (uint64_t)count) {
        return 1;
    }
    if (address >= UINT64_C(0x40000000) &&
        (uint64_t)count <= UINT64_C(0x10000000) &&
        address <= UINT64_C(0x50000000) - (uint64_t)count) {
        return 1;
    }
    return 0;
}

static uint32_t read_build_id(void) {
#ifdef Z8_USB_DEBUG_HOST_TEST
    return g_host_build_id;
#else
    return *ROM_BUILD_ID_PTR;
#endif
}

/* ============================================================================
 * 3. Portable FXP2 Transport State Machine (Lock-Free Handshake + Single Job)
 * ============================================================================ */
static int ptp_trylock(Z8NfPtp *p) {
    uint32_t expected = 0u;
    return p && atomic_compare_exchange_strong_explicit(
        &p->locked, &expected, 1u, memory_order_acquire, memory_order_relaxed);
}

static void ptp_unlock(Z8NfPtp *p) {
    atomic_store_explicit(&p->locked, 0u, memory_order_release);
}

static void clear_buffers(Z8NfPtp *p) {
    p->request_bytes = 0u;
    p->response_bytes = 0u;
    p->completion_bytes = 0u;
    memset(p->request, 0, sizeof(p->request));
    memset(p->response, 0, sizeof(p->response));
    memset(p->completion, 0, sizeof(p->completion));
    atomic_store_explicit(&p->completed, 0u, memory_order_release);
}

static void reset_session(Z8NfPtp *p, uint32_t generation) {
    p->observed_generation = generation;
    p->session = 0u;
    p->request_id = 0u;
    p->job = NF_PTP_JOB_IDLE;
    p->cancel_requested = 0u;
    clear_buffers(p);
}

static uint32_t sync_gate(Z8NfPtp *p) {
    uint32_t g = atomic_load_explicit(&p->generation, memory_order_acquire);
    if (g != p->observed_generation) {
        if (p->job == NF_PTP_JOB_RUNNING) return NF_PTP_BUSY;
        reset_session(p, g);
    }
    return (atomic_load_explicit(&p->enabled, memory_order_acquire) && g != UINT32_MAX)
        ? NF_PTP_OK : NF_PTP_CLOSED;
}

void z8_nf_ptp_init(Z8NfPtp *p) {
    memset(p, 0, sizeof(*p));
    p->bytes = (uint32_t)sizeof(*p);
    atomic_init(&p->enabled, 0u);
    atomic_init(&p->generation, 1u);
    atomic_init(&p->locked, 0u);
    atomic_init(&p->completed, 0u);
    p->observed_generation = 1u;
    atomic_init(&p->backend_session, 0u);
    __atomic_store_n(&p->magic, Z8_NF_PTP_MAGIC, __ATOMIC_RELEASE);
}

void z8_nf_ptp_disconnect(Z8NfPtp *p) {
    if (!p) return;
    uint32_t old = atomic_load_explicit(&p->generation, memory_order_relaxed);
    while (old != UINT32_MAX && !atomic_compare_exchange_weak_explicit(
               &p->generation, &old, old + 1u,
               memory_order_acq_rel, memory_order_relaxed)) {
    }
    if (ptp_trylock(p)) {
        if (p->job != NF_PTP_JOB_RUNNING) {
            reset_session(p, atomic_load_explicit(&p->generation, memory_order_acquire));
        }
        ptp_unlock(p);
    }
}

void z8_nf_ptp_enable(Z8NfPtp *p, int enable) {
    if (!p) return;
    atomic_store_explicit(&p->enabled, 0u, memory_order_release);
    z8_nf_ptp_disconnect(p);
    if (enable && atomic_load_explicit(&p->generation, memory_order_acquire) != UINT32_MAX) {
        atomic_store_explicit(&p->enabled, 1u, memory_order_release);
    }
}

uint32_t z8_nf_ptp_hello(Z8NfPtp *p, uint8_t out[64]) {
    if (!out) return NF_PTP_ARGUMENT;
    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    uint32_t r = sync_gate(p);
    if (r == NF_PTP_OK && (p->job == NF_PTP_JOB_QUEUED || p->job == NF_PTP_JOB_RUNNING)) {
        r = NF_PTP_BUSY;
    }
    if (r == NF_PTP_OK && p->session_sequence == UINT32_MAX) {
        r = NF_PTP_CLOSED;
    }
    if (r == NF_PTP_OK) {
        reset_session(p, p->observed_generation);
        p->session = ((uint64_t)p->observed_generation << 32u) | (uint64_t)(++p->session_sequence);
        atomic_store_explicit(&p->backend_session, p->session, memory_order_release);
        memset(out, 0, 64u);
        memcpy(out, "FXP2", 4u);
        z8_nf_ptp_put32(out + 4u, NF_PTP_VERSION);
        z8_nf_ptp_put64(out + 8u, p->session);
        z8_nf_ptp_put32(out + 16u, NF_PTP_PAYLOAD);
        z8_nf_ptp_put32(out + 20u, NF_PTP_CAPS);
        z8_nf_ptp_put32(out + 24u, 311u);
        z8_nf_ptp_put32(out + 28u, 1u);
        z8_nf_ptp_put32(out + 32u, 0u);
        z8_nf_ptp_put32(out + 36u, NF_PTP_FLAG_CONTROL);
        copy_cstr(out + 40u, "Nikon Z8", 24u);
    }
    ptp_unlock(p);
    return r;
}

uint32_t z8_nf_ptp_submit(Z8NfPtp *p, const uint8_t *in, uint32_t bytes) {
    if (!in || bytes < NF_PTP_HEADER || bytes > NF_PTP_FRAME ||
        memcmp(in, "FXP2", 4u) != 0 || in[4] != NF_PTP_VERSION || in[5] != 0u ||
        z8_nf_ptp_get32(in + 20u) != bytes - NF_PTP_HEADER ||
        z8_nf_ptp_get32(in + 24u) != 0u || !z8_nf_ptp_get32(in + 16u)) {
        return NF_PTP_ARGUMENT;
    }
    if (z8_nf_ptp_crc32(in, bytes) != z8_nf_ptp_get32(in + 28u)) {
        return NF_PTP_INTEGRITY;
    }
    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    uint32_t r = sync_gate(p);
    uint32_t id = z8_nf_ptp_get32(in + 16u);
    if (r == NF_PTP_OK && (!p->session || z8_nf_ptp_get64(in + 8u) != p->session)) {
        r = NF_PTP_STALE;
    }
    if (r == NF_PTP_OK && id == p->request_id) {
        r = (p->job != NF_PTP_JOB_CANCELLED && p->job != NF_PTP_JOB_RELEASED &&
             bytes == p->request_bytes && memcmp(in, p->request, bytes) == 0)
            ? NF_PTP_OK : NF_PTP_STALE;
    } else if (r == NF_PTP_OK) {
        if (id < p->request_id) {
            r = NF_PTP_STALE;
        } else if (p->job == NF_PTP_JOB_QUEUED || p->job == NF_PTP_JOB_RUNNING) {
            r = NF_PTP_BUSY;
        } else {
            memcpy(p->request, in, bytes);
            p->request_bytes = bytes;
            p->request_id = id;
            p->response_bytes = 0u;
            p->cancel_requested = 0u;
            p->job = NF_PTP_JOB_QUEUED;
        }
    }
    if (r != NF_PTP_OK && p->rejected != UINT32_MAX) ++p->rejected;
    ptp_unlock(p);
    return r;
}

uint32_t z8_nf_ptp_fetch(Z8NfPtp *p, uint64_t session, uint32_t id, uint32_t offset,
                         uint8_t *out, uint32_t capacity, uint32_t *bytes) {
    if (bytes) *bytes = 0u;
    if (!out || !bytes || !capacity || capacity > NF_PTP_FRAME) return NF_PTP_ARGUMENT;
    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    uint32_t r = sync_gate(p);
    if (r == NF_PTP_OK && (!session || session != p->session || !id || id != p->request_id)) {
        r = NF_PTP_STALE;
    }
    if (r == NF_PTP_OK && (p->job == NF_PTP_JOB_CANCELLED || p->job == NF_PTP_JOB_RELEASED)) {
        r = NF_PTP_STALE;
    }
    if (r == NF_PTP_OK && p->job != NF_PTP_JOB_DONE) {
        r = NF_PTP_BUSY;
    }
    if (r == NF_PTP_OK && offset > p->response_bytes) {
        r = NF_PTP_ARGUMENT;
    }
    if (r == NF_PTP_OK) {
        uint32_t n = p->response_bytes - offset;
        if (n > capacity) n = capacity;
        memcpy(out, p->response + offset, n);
        *bytes = n;
    }
    ptp_unlock(p);
    return r;
}

uint32_t z8_nf_ptp_control(Z8NfPtp *p, uint64_t session, uint32_t id, uint32_t action,
                           uint8_t out[NF_PTP_CONTROL_BYTES]) {
    if (!out || action > NF_PTP_CTL_RELEASE) return NF_PTP_ARGUMENT;
    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    uint32_t r = sync_gate(p);
    if (r == NF_PTP_OK && (!session || session != p->session || !id || id != p->request_id)) {
        r = NF_PTP_STALE;
    }
    if (r == NF_PTP_OK && action == NF_PTP_CTL_CANCEL) {
        if (p->job != NF_PTP_JOB_RELEASED) {
            p->cancel_requested = 1u;
            if (p->job != NF_PTP_JOB_RUNNING) {
                clear_buffers(p);
                p->job = NF_PTP_JOB_CANCELLED;
            }
        }
    } else if (r == NF_PTP_OK && action == NF_PTP_CTL_RELEASE) {
        if (p->job == NF_PTP_JOB_RUNNING || p->job == NF_PTP_JOB_QUEUED) {
            r = NF_PTP_BUSY;
        } else {
            clear_buffers(p);
            p->job = NF_PTP_JOB_RELEASED;
        }
    }
    if (r == NF_PTP_OK) {
        memset(out, 0, NF_PTP_CONTROL_BYTES);
        memcpy(out, "FXC1", 4u);
        z8_nf_ptp_put32(out + 4u, 1u);
        z8_nf_ptp_put32(out + 8u, id);
        z8_nf_ptp_put32(out + 12u, p->job);
        z8_nf_ptp_put32(out + 16u, p->cancel_requested);
        z8_nf_ptp_put32(out + 20u, p->response_bytes);
        z8_nf_ptp_put64(out + 24u, session);
    }
    ptp_unlock(p);
    return r;
}

uint32_t z8_nf_ptp_extend_operations(uint8_t *out, uint32_t capacity,
                                     const uint8_t *in, uint32_t input_bytes) {
    if (!out || !in || input_bytes < 4u) return 0u;
    uint32_t count = z8_nf_ptp_get32(in);
    if (count > (input_bytes - 4u) / 2u) return 0u;
    uint32_t missing = (1u << NF_PTP_OP_COUNT) - 1u;
#ifdef Z8_USB_DEBUG_READ_ONLY
    /* In read-only builds, do not advertise 0x95E4 BULK_WRITE */
    missing &= ~(1u << (NF_PTP_BULK_WRITE - NF_PTP_HELLO));
#endif
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t op = (uint32_t)in[4u + i * 2u] | ((uint32_t)in[5u + i * 2u] << 8u);
        if (op >= NF_PTP_HELLO && op <= NF_PTP_OP_LAST) {
            missing &= ~(1u << (op - NF_PTP_HELLO));
        }
    }
    uint32_t extra = 0u;
    for (uint32_t i = 0u; i < NF_PTP_OP_COUNT; ++i) {
        extra += (missing >> i) & 1u;
    }
    if (count > (UINT32_MAX - 4u) / 2u - extra) return 0u;
    uint32_t original = 4u + count * 2u;
    uint32_t total = original + extra * 2u;
    if (total > capacity ||
        (uintptr_t)out > UINTPTR_MAX - total ||
        (uintptr_t)in > UINTPTR_MAX - original) {
        return 0u;
    }
    if (out != in &&
        (uintptr_t)out < (uintptr_t)in + original &&
        (uintptr_t)in < (uintptr_t)out + total) {
        return 0u;
    }
    if (out != in) memcpy(out, in, original);
    uint32_t at = original;
    for (uint32_t i = 0u; i < NF_PTP_OP_COUNT; ++i) {
        if (missing & (1u << i)) {
            uint32_t op = NF_PTP_HELLO + i;
            out[at++] = (uint8_t)op;
            out[at++] = (uint8_t)(op >> 8u);
        }
    }
    z8_nf_ptp_put32(out, count + extra);
    return total;
}

/* ============================================================================
 * 3b. High-Speed USB 3.2 Bulk Write (0x95E4) & Read-Only Bulk Read (0x95E5)
 * ============================================================================ */
uint32_t z8_nf_ptp_bulk_write(Z8NfPtp *p, uint64_t session, uint32_t offset,
                              uint32_t chunk_len, uint32_t expected_crc,
                              const uint8_t *data) {
    if (!p || !data || chunk_len == 0u || chunk_len > NF_PTP_BULK_MAX) {
        return NF_PTP_ARGUMENT;
    }
    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    uint32_t r = sync_gate(p);
    uint32_t gen = p->observed_generation;
    if (r == NF_PTP_OK && (!session || !p->session || session != p->session)) {
        r = NF_PTP_STALE;
    }
    if (r == NF_PTP_OK && !z8_nf_ptp_active()) {
        r = NF_PTP_CLOSED;
    }
    if (r != NF_PTP_OK && p->rejected != UINT32_MAX) ++p->rejected;
    ptp_unlock(p);
    if (r != NF_PTP_OK) return r;

#ifndef Z8_USB_DEBUG_READ_ONLY
    r = z8_hil_bulk_append(offset, chunk_len, data, expected_crc);
#else
    (void)offset;
    (void)chunk_len;
    (void)expected_crc;
    (void)data;
    r = NF_PTP_UNSUPPORTED;
#endif
    if (atomic_load_explicit(&p->generation, memory_order_acquire) != gen ||
        !atomic_load_explicit(&p->enabled, memory_order_acquire)) {
        return NF_PTP_STALE;
    }
    if (ptp_trylock(p)) {
        if (r == NF_PTP_OK) {
            if (p->executions != UINT32_MAX) ++p->executions;
        } else if (p->rejected != UINT32_MAX) {
            ++p->rejected;
        }
        ptp_unlock(p);
    }
    return r;
}

uint32_t z8_nf_ptp_bulk_read(Z8NfPtp *p, uint64_t session, uint64_t address,
                             uint32_t count, uint8_t *out, uint32_t capacity,
                             uint32_t *bytes) {
    if (bytes) *bytes = 0u;
    if (!p || !out || !bytes || count == 0u || count > capacity ||
        !z8_nf_ptp_read_allowed_bulk(address, count)) {
        return NF_PTP_ARGUMENT;
    }
    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    uint32_t r = sync_gate(p);
    uint32_t gen = p->observed_generation;
    if (r == NF_PTP_OK && (!session || !p->session || session != p->session)) {
        r = NF_PTP_STALE;
    }
    if (r == NF_PTP_OK && !z8_nf_ptp_active()) {
        r = NF_PTP_CLOSED;
    }
    if (r != NF_PTP_OK && p->rejected != UINT32_MAX) ++p->rejected;
    ptp_unlock(p);
    if (r != NF_PTP_OK) return r;

#ifdef Z8_USB_DEBUG_HOST_TEST
    if (!g_host_reader || !g_host_reader(address, count, out)) return NF_PTP_ARGUMENT;
#else
    uintptr_t sa = (uintptr_t)address;
    uintptr_t da = (uintptr_t)out;
    uint32_t rem = count;
    if (((sa | da) & 7u) == 0u) {
        const volatile uint64_t *s64 = (const volatile uint64_t *)sa;
        uint64_t *d64 = (uint64_t *)da;
        uint32_t q = rem >> 3u;
        for (uint32_t i = 0u; i < q; ++i) d64[i] = s64[i];
        sa += (uintptr_t)(q << 3u);
        da += (uintptr_t)(q << 3u);
        rem &= 7u;
    } else if (((sa | da) & 3u) == 0u) {
        const volatile uint32_t *s32 = (const volatile uint32_t *)sa;
        uint32_t *d32 = (uint32_t *)da;
        uint32_t w = rem >> 2u;
        for (uint32_t i = 0u; i < w; ++i) d32[i] = s32[i];
        sa += (uintptr_t)(w << 2u);
        da += (uintptr_t)(w << 2u);
        rem &= 3u;
    }
    const volatile uint8_t *s8 = (const volatile uint8_t *)sa;
    uint8_t *d8 = (uint8_t *)da;
    for (uint32_t i = 0u; i < rem; ++i) d8[i] = s8[i];
#endif
    if (atomic_load_explicit(&p->generation, memory_order_acquire) != gen ||
        !atomic_load_explicit(&p->enabled, memory_order_acquire)) {
        return NF_PTP_STALE;
    }
    *bytes = count;
    if (ptp_trylock(p)) {
        if (p->executions != UINT32_MAX) ++p->executions;
        ptp_unlock(p);
    }
    return NF_PTP_OK;
}

/* ============================================================================
 * 4. Strictly Read-Only Diagnostic Backend + Optional HIL Dispatch
 * ============================================================================ */
static uint32_t handle_identity(const uint8_t *in, uint32_t bytes,
                                uint8_t *out, uint32_t *count) {
    (void)in;
    if (bytes != 0u || *count < NF_PTP_IDENTITY_BYTES) {
        *count = 0u;
        return NF_PTP_ARGUMENT;
    }
    memset(out, 0, NF_PTP_IDENTITY_BYTES);
    memcpy(out, "FXI1", 4u);
    z8_nf_ptp_put32(out + 4u, 1u);
    z8_nf_ptp_put32(out + 8u, NF_PTP_IDENTITY_BYTES);
    z8_nf_ptp_put32(out + 12u, NF_PTP_VERSION);
    z8_nf_ptp_put32(out + 16u, 1u);
    z8_nf_ptp_put32(out + 20u, 1u);
    z8_nf_ptp_put32(out + 24u, 1u);
    z8_nf_ptp_put32(out + 28u, NF_PTP_CAPS);
    z8_nf_ptp_put32(out + 32u, 311u);
    z8_nf_ptp_put32(out + 36u, 1u);
    z8_nf_ptp_put32(out + 40u, NF_PTP_FLAG_BUILD_ID | NF_PTP_FLAG_CONTROL);
    memcpy(out + 64u, k_tag_app, 32u);
    memcpy(out + 96u, k_tag_target, 32u);
    memcpy(out + 128u, k_tag_build, 32u);
    z8_nf_ptp_put32(out + 128u, read_build_id());
    copy_cstr(out + 160u, "Nikon Z8", 48u);
    copy_cstr(out + 208u, "C 3.11", 32u);
    *count = NF_PTP_IDENTITY_BYTES;
    return NF_PTP_OK;
}

static uint32_t handle_rtos_monitor_ro(const uint8_t *in, uint32_t bytes,
                                       uint8_t *out, uint32_t *count) {
    if (bytes < 4u) return NF_PTP_ARGUMENT;
    uint32_t subop = z8_nf_ptp_get32(in);
    in += 4u;
    bytes -= 4u;

    /* Subop 0: Read-only EL1 system registers snapshot (FXT1, 96 B). */
    if (subop == 0u) {
        if (bytes != 0u || *count < 96u) return NF_PTP_ARGUMENT;
        uint64_t regs[10];
#if defined(__aarch64__) && !defined(Z8_USB_DEBUG_HOST_TEST)
        __asm__ volatile(
            "mrs %0, CurrentEL\n\t"
            "mrs %1, daif\n\t"
            "mrs %2, ttbr0_el1\n\t"
            "mrs %3, ttbr1_el1\n\t"
            "mrs %4, tcr_el1\n\t"
            "mrs %5, mair_el1\n\t"
            "mrs %6, vbar_el1\n\t"
            "mrs %7, tpidrro_el0\n\t"
            "mrs %8, cntpct_el0\n\t"
            "mrs %9, cntfrq_el0"
            : "=r"(regs[0]), "=r"(regs[1]), "=r"(regs[2]), "=r"(regs[3]), "=r"(regs[4]),
              "=r"(regs[5]), "=r"(regs[6]), "=r"(regs[7]), "=r"(regs[8]), "=r"(regs[9])
            :
            : "memory");
#else
        for (uint32_t i = 0u; i < 10u; ++i) regs[i] = UINT64_C(0x1000) + i;
#endif
        memset(out, 0, 96u);
        memcpy(out, "FXT1", 4u);
        z8_nf_ptp_put32(out + 4u, 1u);
        z8_nf_ptp_put32(out + 8u, 1u); /* bit0=read-only monitor ONLY */
        for (uint32_t i = 0u; i < 10u; ++i) {
            z8_nf_ptp_put64(out + 16u + i * 8u, regs[i]);
        }
        *count = 96u;
        return NF_PTP_OK;
    }

    /* Subop 2: Strictly bounded READ-ONLY DRAM/ROM memory peek (1..1008 B). */
    if (subop == 2u) {
        if (bytes != 12u) return NF_PTP_ARGUMENT;
        uint64_t address = z8_nf_ptp_get64(in);
        uint32_t n = z8_nf_ptp_get32(in + 8u);
        if (n > *count || !z8_nf_ptp_read_allowed(address, n)) {
            return NF_PTP_ARGUMENT;
        }
#ifdef Z8_USB_DEBUG_HOST_TEST
        if (!g_host_reader || !g_host_reader(address, n, out)) return NF_PTP_ARGUMENT;
#else
        const volatile uint8_t *src = (const volatile uint8_t *)(uintptr_t)address;
        for (uint32_t i = 0u; i < n; ++i) {
            out[i] = src[i];
        }
#endif
        *count = n;
        return NF_PTP_OK;
    }

    /* ALL write (3), translate (1), shell/call (4..8) subops strictly rejected! */
    return NF_PTP_UNSUPPORTED;
}

static uint32_t execute_backend(const Z8NfPtp *p, uint16_t op,
                                const uint8_t *in, uint32_t bytes,
                                uint8_t *out, uint32_t *count) {
    if (op == NF_PTP_OP_IDENTITY) {
        return handle_identity(in, bytes, out, count);
    }
    if (op == NF_PTP_OP_ECHO) {
        if (bytes > *count) return NF_PTP_ARGUMENT;
        if (bytes) memcpy(out, in, bytes);
        *count = bytes;
        return NF_PTP_OK;
    }
    if (op == NF_PTP_OP_RTOS_MONITOR) {
        return handle_rtos_monitor_ro(in, bytes, out, count);
    }
    if (op == NF_PTP_OP_STATUS) {
        if (bytes != 0u || *count < 32u) return NF_PTP_ARGUMENT;
        const volatile Z8NfControlState *c = z8_nf_ctrl();
        uint32_t bp = __atomic_load_n(&c->boot_phase, __ATOMIC_ACQUIRE);
        uint32_t sb = __atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE);
        memset(out, 0, 32u);
        z8_nf_ptp_put32(out + 0u, 311u);
        z8_nf_ptp_put32(out + 4u, (uint32_t)z8_nf_ptp_active());
        z8_nf_ptp_put32(out + 8u, NF_PTP_CAPS);
        z8_nf_ptp_put32(out + 12u, read_build_id());
        z8_nf_ptp_put32(out + 16u, (bp & 0xffu) | ((sb & 0xffu) << 8u));
        z8_nf_ptp_put32(out + 20u, p->executions);
        z8_nf_ptp_put32(out + 24u, p->rejected);
        z8_nf_ptp_put32(out + 28u, Z8_NF_CTRL_MAGIC);
        *count = 32u;
        return NF_PTP_OK;
    }
#ifndef Z8_USB_DEBUG_READ_ONLY
    if (op == NF_PTP_OP_HIL_CTRL) {
        return z8_hil_ptp_handle(in, bytes, out, count);
    }
#endif
    return NF_PTP_UNSUPPORTED;
}

static uint32_t publish_completion(Z8NfPtp *p) {
    uint32_t r = NF_PTP_OK;
    uint32_t gen = atomic_load_explicit(&p->generation, memory_order_acquire);
    if (p->completion_generation != gen ||
        !atomic_load_explicit(&p->enabled, memory_order_acquire)) {
        if (p->discarded != UINT32_MAX) ++p->discarded;
        reset_session(p, gen);
        r = NF_PTP_CLOSED;
    } else if (p->cancel_requested) {
        if (p->discarded != UINT32_MAX) ++p->discarded;
        clear_buffers(p);
        p->job = NF_PTP_JOB_CANCELLED;
    } else {
        memcpy(p->response, p->completion, p->completion_bytes);
        p->response_bytes = p->completion_bytes;
        p->job = NF_PTP_JOB_DONE;
        memset(p->completion, 0, sizeof(p->completion));
        p->completion_bytes = 0u;
    }
    atomic_store_explicit(&p->completed, 0u, memory_order_release);
    return r;
}

uint32_t z8_nf_ptp_poll_state(Z8NfPtp *p) {
    if (!p) return NF_PTP_ARGUMENT;
    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    if (atomic_load_explicit(&p->completed, memory_order_acquire)) {
        uint32_t res = publish_completion(p);
        ptp_unlock(p);
        return res;
    }
    uint32_t r = sync_gate(p);
    if (r != NF_PTP_OK || p->job != NF_PTP_JOB_QUEUED) {
        ptp_unlock(p);
        return r;
    }
    uint32_t generation = p->observed_generation;
    uint32_t bytes = p->request_bytes;
    memcpy(p->work_in, p->request, bytes);
    p->job = NF_PTP_JOB_RUNNING;
    if (p->executions != UINT32_MAX) ++p->executions;
    ptp_unlock(p);

    memset(p->work_out, 0, sizeof(p->work_out));
    uint16_t op = (uint16_t)((uint16_t)p->work_in[6] | ((uint16_t)p->work_in[7] << 8u));
    uint32_t n = NF_PTP_PAYLOAD;
    r = execute_backend(p, op, p->work_in + NF_PTP_HEADER,
                        bytes - NF_PTP_HEADER, p->work_out + NF_PTP_HEADER, &n);
    if (n > NF_PTP_PAYLOAD) {
        r = NF_PTP_INTEGRITY;
        n = 0u;
    }
    if (r != NF_PTP_OK) n = 0u;

    memcpy(p->work_out, p->work_in, NF_PTP_HEADER);
    z8_nf_ptp_put32(p->work_out + 20u, n);
    z8_nf_ptp_put32(p->work_out + 24u, UINT32_C(0x80000000) | r);
    z8_nf_ptp_put32(p->work_out + 28u, z8_nf_ptp_crc32(p->work_out, NF_PTP_HEADER + n));

    memcpy(p->completion, p->work_out, NF_PTP_HEADER + n);
    p->completion_bytes = NF_PTP_HEADER + n;
    p->completion_generation = generation;
    atomic_store_explicit(&p->completed, 1u, memory_order_release);

    if (!ptp_trylock(p)) return NF_PTP_BUSY;
    if (atomic_load_explicit(&p->completed, memory_order_acquire)) {
        r = publish_completion(p);
    }
    ptp_unlock(p);
    return r;
}

/* ============================================================================
 * 5. Bare-Metal Z8 C 3.11 Lifecycle & Native PTP Dispatcher Hooks
 * ============================================================================ */
int z8_nf_ptp_active(void) {
#ifdef Z8_USB_DEBUG_HOST_TEST
    return g_host_active ? 1 : 0;
#else
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return 0;
    if (__atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u) return 0;
    if (__atomic_load_n(&c->boot_phase, __ATOMIC_ACQUIRE) != Z8_NF_BOOT_ACTIVE) return 0;
    if (__atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_NF_STANDBY_QUIESCE_VA,
                        __ATOMIC_ACQUIRE) != 0u) {
        return 0;
    }
    return 1;
#endif
}

#ifndef Z8_USB_DEBUG_HOST_TEST

static Z8NfPtp *ptp_state_get(int create) {
    FxRegistry *g = fx_registry((uintptr_t *)(uintptr_t)Z8_NF_REGISTRY_ROOT_VA, create);
    if (!g) return NULL;
    uintptr_t raw = __atomic_load_n(&g->spare[2], __ATOMIC_ACQUIRE);
    if (fx_registry_ram(raw, sizeof(Z8NfPtp))) {
        Z8NfPtp *s = (Z8NfPtp *)raw;
        if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z8_NF_PTP_MAGIC &&
            s->bytes == (uint32_t)sizeof(Z8NfPtp)) {
            return s;
        }
    }
    if (!create || raw != 0u) return NULL;
    Z8NfPtp *s = (Z8NfPtp *)ROM_HEAP_ALLOC((uint32_t)sizeof(Z8NfPtp), 0u);
    if (!s) return NULL;
    z8_nf_ptp_init(s);
    if (!fx_registry_claim(&g->spare[2], (uintptr_t)s)) {
        ROM_HEAP_FREE(s);
        raw = __atomic_load_n(&g->spare[2], __ATOMIC_ACQUIRE);
        if (!fx_registry_ram(raw, sizeof(Z8NfPtp))) return NULL;
        s = (Z8NfPtp *)raw;
        return (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z8_NF_PTP_MAGIC &&
                s->bytes == (uint32_t)sizeof(Z8NfPtp)) ? s : NULL;
    }
    return s;
}

void z8_nf_ptp_poll(void) {
    if (!z8_nf_ptp_active()) {
        Z8NfPtp *p = ptp_state_get(0);
        if (p && atomic_load_explicit(&p->enabled, memory_order_acquire)) {
            z8_nf_ptp_enable(p, 0);
        }
        return;
    }
    Z8NfPtp *p = ptp_state_get(1);
    if (!p) return;
    if (!atomic_load_explicit(&p->enabled, memory_order_acquire)) {
        z8_nf_ptp_enable(p, 1);
    }
    (void)z8_nf_ptp_poll_state(p);
}

void z8_nf_ptp_quiesce(void) {
    Z8NfPtp *p = ptp_state_get(0);
    if (p) z8_nf_ptp_enable(p, 0);
}

uint32_t z8_nf_ptp_status_ui(uint32_t *executions_out) {
    Z8NfPtp *p = ptp_state_get(0);
    if (executions_out) *executions_out = p ? p->executions : 0u;
    if (!p || !z8_nf_ptp_active()) return 0u;
    return atomic_load_explicit(&p->enabled, memory_order_acquire) ? 1u : 0u;
}

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t ptp_send_response(const uint8_t *req, uint32_t code, uint32_t mode) {
    ROM_PTP_RESPONSE(req, code, 0u, NULL, mode);
    return (code == 0x2001u) ? 1u : 0u;
}

static uint32_t ptp_map_error(uint32_t r) {
    if (r == NF_PTP_OK) return 0x2001u;
    if (r == NF_PTP_BUSY) return 0x2019u;
    if (r == NF_PTP_CLOSED || r == NF_PTP_UNSUPPORTED) return 0x2005u;
    return 0x201du;
}

static uint32_t ptp_buffer(const Z8NfPtpDescriptor *d, const uint8_t *q,
                           uint8_t **out, uint32_t *bytes) {
    (void)d;
    (void)q;
    *out = ROM_PTP_PAYLOAD();
    uint32_t cap = ROM_PTP_CAPACITY();
    *bytes = (cap < NF_PTP_FRAME) ? cap : NF_PTP_FRAME;
    return (*out && *bytes == NF_PTP_FRAME) ? 1u : 0u;
}

static uint32_t ptp_buffer_bulk(const Z8NfPtpDescriptor *d, const uint8_t *q,
                                uint8_t **out, uint32_t *bytes) {
    (void)d;
    (void)q;
    *out = ROM_PTP_PAYLOAD();
    uint32_t cap = ROM_PTP_CAPACITY();
    *bytes = (cap < NF_PTP_BULK_MAX) ? cap : NF_PTP_BULK_MAX;
    return (*out && *bytes >= NF_PTP_FRAME) ? 1u : 0u;
}

static uint32_t ptp_preflight(const Z8NfPtpDescriptor *d, const uint8_t *q) {
    uint32_t mode = (d->direction == 1u) ? 2u : 0u;
    uint32_t expected = (d->opcode == NF_PTP_FETCH ||
                         d->opcode == NF_PTP_BULK_WRITE ||
                         d->opcode == NF_PTP_BULK_READ) ? 32u :
                        (d->opcode == NF_PTP_CONTROL) ? 28u : 12u;
    if (z8_nf_ptp_get32(q) != expected || rd_u16(q + 4u) != 1u ||
        rd_u16(q + 6u) != d->opcode) {
        return ptp_send_response(q, 0x201du, mode);
    }
    return 1u;
}

static uint32_t ptp_execute(const Z8NfPtpDescriptor *d, const uint8_t *q) {
    if (!ptp_preflight(d, q)) return 0u;
    Z8NfPtp *p = ptp_state_get(0);
    if (!p) return ptp_send_response(q, 0x2005u, (d->direction == 1u) ? 2u : 0u);
    uint8_t *payload = ROM_PTP_PAYLOAD();
    uint32_t cap = ROM_PTP_CAPACITY();
    if (!payload || cap < NF_PTP_FRAME) {
        return ptp_send_response(q, 0x2002u, (d->direction == 1u) ? 2u : 0u);
    }
    uint32_t r = NF_PTP_UNSUPPORTED;
    uint32_t n = 0u;
    if (d->opcode == NF_PTP_BULK_WRITE) {
        const uint8_t *incoming = ROM_PTP_INCOMING();
        if (!incoming) return ptp_send_response(q, 0x2007u, 0u);
        uint32_t total = z8_nf_ptp_get32(incoming);
        uint32_t chunk_len = z8_nf_ptp_get32(q + 24u);
        uint32_t max_cap = (cap < NF_PTP_BULK_MAX) ? cap : NF_PTP_BULK_MAX;
        if (chunk_len == 0u || chunk_len > max_cap ||
            total != 12u + chunk_len ||
            rd_u16(incoming + 4u) != 2u || rd_u16(incoming + 6u) != d->opcode ||
            z8_nf_ptp_get32(incoming + 8u) != z8_nf_ptp_get32(q + 8u)) {
            return ptp_send_response(q, 0x201du, 0u);
        }
        r = z8_nf_ptp_bulk_write(p, z8_nf_ptp_get64(q + 12u),
                                 z8_nf_ptp_get32(q + 20u),
                                 chunk_len,
                                 z8_nf_ptp_get32(q + 28u),
                                 payload);
        uint32_t code = (r == NF_PTP_INTEGRITY) ? 0x2007u : ptp_map_error(r);
        return ptp_send_response(q, code, 0u);
    }
    if (d->opcode == NF_PTP_SUBMIT) {
        const uint8_t *incoming = ROM_PTP_INCOMING();
        if (!incoming) return ptp_send_response(q, 0x2007u, 0u);
        uint32_t total = z8_nf_ptp_get32(incoming);
        if (total < 12u || total > 12u + NF_PTP_FRAME ||
            rd_u16(incoming + 4u) != 2u || rd_u16(incoming + 6u) != d->opcode ||
            z8_nf_ptp_get32(incoming + 8u) != z8_nf_ptp_get32(q + 8u)) {
            return ptp_send_response(q, 0x201du, 0u);
        }
        r = z8_nf_ptp_submit(p, payload, total - 12u);
        if (r == NF_PTP_OK && z8_nf_ptp_active()) {
            uint16_t op = rd_u16(payload + 6u);
            int fast_inline = (op != NF_PTP_OP_HIL_CTRL) ||
                              ((total - 12u) >= (NF_PTP_HEADER + 8u) &&
                               z8_nf_ptp_get32(payload + NF_PTP_HEADER + 4u) != 11u);
            if (fast_inline) {
                (void)z8_nf_ptp_poll_state(p);
            }
        }
        return ptp_send_response(q, ptp_map_error(r), 0u);
    }
    if (d->opcode == NF_PTP_HELLO) {
        r = z8_nf_ptp_hello(p, payload);
        n = 64u;
    } else if (d->opcode == NF_PTP_CONTROL) {
        r = z8_nf_ptp_control(p, z8_nf_ptp_get64(q + 12u),
                              z8_nf_ptp_get32(q + 20u),
                              z8_nf_ptp_get32(q + 24u), payload);
        n = NF_PTP_CONTROL_BYTES;
    } else if (d->opcode == NF_PTP_BULK_READ) {
        uint32_t max_cap = (cap < NF_PTP_BULK_MAX) ? cap : NF_PTP_BULK_MAX;
        r = z8_nf_ptp_bulk_read(p, z8_nf_ptp_get64(q + 12u),
                                z8_nf_ptp_get64(q + 20u),
                                z8_nf_ptp_get32(q + 28u),
                                payload, max_cap, &n);
    } else {
        uint32_t maximum = z8_nf_ptp_get32(q + 28u);
        r = z8_nf_ptp_fetch(p, z8_nf_ptp_get64(q + 12u),
                            z8_nf_ptp_get32(q + 20u),
                            z8_nf_ptp_get32(q + 24u),
                            payload, maximum, &n);
    }
    if (r != NF_PTP_OK) return ptp_send_response(q, ptp_map_error(r), 2u);
    uint32_t send_ms = (d->opcode == NF_PTP_BULK_READ) ? 5000u : 1000u;
    uint32_t sent = ROM_PTP_SEND(q, payload, n, send_ms);
    return ptp_send_response(q, (sent & 1u) ? 0x2001u : 0x2007u, (sent & 1u) ? 0u : 1u);
}

static const Z8NfPtpDescriptor k_ptp_rows[6] = {
    { NF_PTP_HELLO,      1u, 0u, 0u, 0u, NULL,            ptp_preflight, ptp_execute, NULL },
    { NF_PTP_SUBMIT,     2u, 0u, 0u, 0u, ptp_buffer,      ptp_preflight, ptp_execute, NULL },
    { NF_PTP_FETCH,      1u, 0u, 0u, 0u, NULL,            ptp_preflight, ptp_execute, NULL },
    { NF_PTP_CONTROL,    1u, 0u, 0u, 0u, NULL,            ptp_preflight, ptp_execute, NULL },
    { NF_PTP_BULK_WRITE, 2u, 0u, 0u, 0u, ptp_buffer_bulk, ptp_preflight, ptp_execute, NULL },
    { NF_PTP_BULK_READ,  1u, 0u, 0u, 0u, NULL,            ptp_preflight, ptp_execute, NULL },
};

const Z8NfPtpDescriptor *z8_nf_ptp_lookup(uint32_t opcode) {
    if (opcode >= NF_PTP_HELLO && opcode <= NF_PTP_BULK_READ) {
        return &k_ptp_rows[opcode - NF_PTP_HELLO];
    }
    return z8_nf_ptp_original_lookup(opcode);
}

void z8_nf_ptp_session(uint32_t session) {
    if (*ROM_PTP_SESSION_PTR != session) {
        z8_nf_ptp_disconnect(ptp_state_get(0));
    }
    z8_nf_ptp_original_session(session);
}

uint32_t z8_nf_ptp_operations(uint8_t *out, uint32_t capacity, const uint8_t *operations) {
    if (operations == ROM_PTP_OPERATIONS_PTR && z8_nf_ptp_active()) {
        Z8NfPtp *p = ptp_state_get(0);
        if (p && atomic_load_explicit(&p->enabled, memory_order_acquire)) {
            uint32_t bytes = z8_nf_ptp_extend_operations(out, capacity, operations,
                                                         ROM_PTP_OPERATIONS_CAP);
            if (bytes) return bytes;
        }
    }
    return z8_nf_ptp_original_operations(out, capacity, operations);
}

#endif /* !Z8_USB_DEBUG_HOST_TEST */
