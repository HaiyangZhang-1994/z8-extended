/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Host C11 ASan + UBSan test suite for z8_nf_ptp.{h,c}
 * Compiled and executed TWICE:
 *   1. Full mode (-DZ8_USB_DEBUG_HOST_TEST=1)
 *   2. Read-only mode (-DZ8_USB_DEBUG_HOST_TEST=1 -DZ8_USB_DEBUG_READ_ONLY=1)
 */
#ifndef V71R7_HOST_TEST
#define V71R7_HOST_TEST 1
#endif
#include "z8_nf_ptp.h"
#include "z8_nf_shared.h"
#ifndef Z8_USB_DEBUG_READ_ONLY
#include "z8_hil_ctrl.h"
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Z8NfControlState z8_nf_host_ctrl;

static int fake_reader(uint64_t address, uint32_t count, uint8_t *out) {
    for (uint32_t i = 0u; i < count; ++i) {
        out[i] = (uint8_t)(((address + i) ^ UINT64_C(0x5A)) & 0xFFu);
    }
    return 1;
}

static uint32_t build_frame(uint8_t *buf, uint64_t session, uint32_t req_id,
                            uint16_t op, const uint8_t *payload, uint32_t plen) {
    memset(buf, 0, NF_PTP_HEADER + plen);
    memcpy(buf, "FXP2", 4u);
    buf[4] = NF_PTP_VERSION;
    buf[5] = 0u;
    buf[6] = (uint8_t)(op & 0xFFu);
    buf[7] = (uint8_t)(op >> 8u);
    z8_nf_ptp_put64(buf + 8u, session);
    z8_nf_ptp_put32(buf + 16u, req_id);
    z8_nf_ptp_put32(buf + 20u, plen);
    z8_nf_ptp_put32(buf + 24u, 0u);
    if (plen && payload) {
        memcpy(buf + NF_PTP_HEADER, payload, plen);
    }
    z8_nf_ptp_put32(buf + 28u, z8_nf_ptp_crc32(buf, NF_PTP_HEADER + plen));
    return NF_PTP_HEADER + plen;
}

static uint32_t rpc_roundtrip(Z8NfPtp *p, uint64_t session, uint32_t req_id,
                              uint16_t op, const uint8_t *in, uint32_t in_len,
                              uint8_t *out, uint32_t *out_len) {
    uint8_t frame[NF_PTP_FRAME];
    uint32_t flen = build_frame(frame, session, req_id, op, in, in_len);
    assert(z8_nf_ptp_submit(p, frame, flen) == NF_PTP_OK);
    assert(z8_nf_ptp_poll_state(p) == NF_PTP_OK);

    uint8_t resp[NF_PTP_FRAME];
    uint32_t got = 0u;
    assert(z8_nf_ptp_fetch(p, session, req_id, 0u, resp, sizeof(resp), &got) == NF_PTP_OK);
    assert(got >= NF_PTP_HEADER);
    assert(memcmp(resp, "FXP2", 4u) == 0);
    assert(z8_nf_ptp_get32(resp + 28u) == z8_nf_ptp_crc32(resp, got));

    uint32_t plen = z8_nf_ptp_get32(resp + 20u);
    uint32_t status_word = z8_nf_ptp_get32(resp + 24u);
    assert((status_word & UINT32_C(0x80000000)) != 0u);
    assert(got == NF_PTP_HEADER + plen);
    if (out && out_len) {
        assert(plen <= *out_len);
        if (plen) memcpy(out, resp + NF_PTP_HEADER, plen);
        *out_len = plen;
    }
    return status_word & UINT32_C(0x7FFFFFFF);
}

static uint32_t plain_crc32(const uint8_t *p, uint32_t n) {
    uint32_t c = UINT32_MAX;
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xedb88320));
        }
    }
    return ~c;
}

static void test_hello_and_basic_ops(void) {
    Z8NfPtp p;
    z8_nf_ptp_init(&p);
    z8_nf_ptp_enable(&p, 1);

    uint8_t hello[64];
    assert(z8_nf_ptp_hello(&p, hello) == NF_PTP_OK);
    assert(memcmp(hello, "FXP2", 4u) == 0);
    assert(z8_nf_ptp_get32(hello + 4u) == NF_PTP_VERSION);
    uint64_t session = z8_nf_ptp_get64(hello + 8u);
    assert(session != 0u);
    assert(z8_nf_ptp_get32(hello + 16u) == NF_PTP_PAYLOAD);
    assert(z8_nf_ptp_get32(hello + 20u) == NF_PTP_CAPS);
    assert(z8_nf_ptp_get32(hello + 24u) == 311u);
    /* Bit 0 (raw RAM write) MUST NEVER be advertised. */
    assert((z8_nf_ptp_get32(hello + 36u) & 1u) == 0u);
    assert((z8_nf_ptp_get32(hello + 36u) & NF_PTP_FLAG_CONTROL) != 0u);
    assert(strcmp((const char *)(hello + 40u), "Nikon Z8") == 0);

    uint8_t out[NF_PTP_PAYLOAD];
    uint32_t olen = sizeof(out);
    assert(rpc_roundtrip(&p, session, 1u, NF_PTP_OP_STATUS, NULL, 0u, out, &olen) == NF_PTP_OK);
    assert(olen == 32u);
    assert(z8_nf_ptp_get32(out + 0u) == 311u);
    assert(z8_nf_ptp_get32(out + 8u) == NF_PTP_CAPS);
    assert(z8_nf_ptp_get32(out + 12u) == UINT32_C(0x01031200));

    const uint8_t msg[] = "z8-extended-usb";
    olen = sizeof(out);
    assert(rpc_roundtrip(&p, session, 2u, NF_PTP_OP_ECHO, msg, sizeof(msg), out, &olen) == NF_PTP_OK);
    assert(olen == sizeof(msg));
    assert(memcmp(out, msg, sizeof(msg)) == 0);

    olen = sizeof(out);
    assert(rpc_roundtrip(&p, session, 3u, NF_PTP_OP_IDENTITY, NULL, 0u, out, &olen) == NF_PTP_OK);
    assert(olen == NF_PTP_IDENTITY_BYTES);
    assert(memcmp(out, "FXI1", 4u) == 0);
    assert(z8_nf_ptp_get32(out + 128u) == UINT32_C(0x01031200));

    /* Control status / release */
    uint8_t ctl[NF_PTP_CONTROL_BYTES];
    assert(z8_nf_ptp_control(&p, session, 3u, NF_PTP_CTL_STATUS, ctl) == NF_PTP_OK);
    assert(z8_nf_ptp_control(&p, session, 3u, NF_PTP_CTL_RELEASE, ctl) == NF_PTP_OK);

    /* Disconnect invalidates session */
    z8_nf_ptp_disconnect(&p);
    assert(z8_nf_ptp_control(&p, session, 3u, NF_PTP_CTL_STATUS, ctl) == NF_PTP_STALE);
}

static void test_rtos_monitor_strict_readonly(void) {
    Z8NfPtp p;
    z8_nf_ptp_init(&p);
    z8_nf_ptp_enable(&p, 1);

    uint8_t hello[64];
    assert(z8_nf_ptp_hello(&p, hello) == NF_PTP_OK);
    uint64_t session = z8_nf_ptp_get64(hello + 8u);

    uint8_t req[32];
    uint8_t out[NF_PTP_PAYLOAD];
    uint32_t olen;

    /* Subop 0: sysregs (96 B) */
    z8_nf_ptp_put32(req, 0u);
    olen = sizeof(out);
    assert(rpc_roundtrip(&p, session, 10u, NF_PTP_OP_RTOS_MONITOR, req, 4u, out, &olen) == NF_PTP_OK);
    assert(olen == 96u);
    assert(z8_nf_ptp_get32(out + 8u) == 1u);

    /* Subop 2: valid DRAM & ROM peeks */
    z8_nf_ptp_put32(req, 2u);
    z8_nf_ptp_put64(req + 4u, UINT64_C(0x0A1171B090));
    z8_nf_ptp_put32(req + 12u, 64u);
    olen = sizeof(out);
    assert(rpc_roundtrip(&p, session, 11u, NF_PTP_OP_RTOS_MONITOR, req, 16u, out, &olen) == NF_PTP_OK);
    assert(olen == 64u);
    assert(out[0] == (uint8_t)((UINT64_C(0x0A1171B090) ^ 0x5Au) & 0xFFu));

    z8_nf_ptp_put32(req, 2u);
    z8_nf_ptp_put64(req + 4u, UINT64_C(0x401FE060));
    z8_nf_ptp_put32(req + 12u, 16u);
    olen = sizeof(out);
    assert(rpc_roundtrip(&p, session, 12u, NF_PTP_OP_RTOS_MONITOR, req, 16u, out, &olen) == NF_PTP_OK);
    assert(olen == 16u);

    /* Subop 2: OOB MMIO, 0x0E unnormalized VA, boundary overflow, len>1008 all rejected */
    const uint64_t bad_addrs[4] = {
        UINT64_C(0x10000000),
        UINT64_C(0x0E1171B090),
        UINT64_C(0x0A40000000) - 4u,
        UINT64_C(0x50000000) - 4u,
    };
    for (uint32_t i = 0u; i < 4u; ++i) {
        z8_nf_ptp_put32(req, 2u);
        z8_nf_ptp_put64(req + 4u, bad_addrs[i]);
        z8_nf_ptp_put32(req + 12u, 8u);
        olen = sizeof(out);
        assert(rpc_roundtrip(&p, session, 20u + i, NF_PTP_OP_RTOS_MONITOR, req, 16u, out, &olen) == NF_PTP_ARGUMENT);
    }

    /* Subop 3 (raw RAM write), 1 (AT), 4..6 (shell/call/Linux) ALWAYS rejected */
    const uint32_t forbidden_subops[5] = { 1u, 3u, 4u, 5u, 6u };
    for (uint32_t i = 0u; i < 5u; ++i) {
        memset(req, 0, sizeof(req));
        z8_nf_ptp_put32(req, forbidden_subops[i]);
        olen = sizeof(out);
        assert(rpc_roundtrip(&p, session, 30u + i, NF_PTP_OP_RTOS_MONITOR, req, 16u, out, &olen) == NF_PTP_UNSUPPORTED);
    }
}

static void test_bulk_read_and_write_modes(void) {
    Z8NfPtp p;
    z8_nf_ptp_init(&p);
    z8_nf_ptp_enable(&p, 1);

    uint8_t hello[64];
    assert(z8_nf_ptp_hello(&p, hello) == NF_PTP_OK);
    uint64_t session = z8_nf_ptp_get64(hello + 8u);

    /* 0x95E5 BULK_READ works in BOTH full and read-only builds */
    uint8_t *buf = (uint8_t *)calloc(1u, 8192u);
    assert(buf != NULL);
    uint32_t got = 0u;
    assert(z8_nf_ptp_bulk_read(&p, session, UINT64_C(0x0A11724400), 4096u, buf, 8192u, &got) == NF_PTP_OK);
    assert(got == 4096u);
    assert(buf[0] == (uint8_t)((UINT64_C(0x0A11724400) ^ 0x5Au) & 0xFFu));
    assert(buf[4095] == (uint8_t)(((UINT64_C(0x0A11724400) + 4095u) ^ 0x5Au) & 0xFFu));

    /* OOB bulk read & stale session rejected */
    assert(z8_nf_ptp_bulk_read(&p, session, UINT64_C(0x10000000), 64u, buf, 8192u, &got) == NF_PTP_ARGUMENT);
    assert(z8_nf_ptp_bulk_read(&p, session, UINT64_C(0x0A00000000), NF_PTP_BULK_MAX + 1u, buf, 8192u, &got) == NF_PTP_ARGUMENT);
    assert(z8_nf_ptp_bulk_read(&p, session ^ 1u, UINT64_C(0x0A00000000), 64u, buf, 8192u, &got) == NF_PTP_STALE);

    /* 0x95E4 BULK_WRITE & OP_HIL_CTRL behavior differs cleanly between full and RO */
    uint8_t chunk[128];
    for (uint32_t i = 0u; i < sizeof(chunk); ++i) chunk[i] = (uint8_t)(i * 3u);
    uint32_t crc = plain_crc32(chunk, sizeof(chunk));

    uint8_t hil_ping[8];
    memcpy(hil_ping, "HIL1", 4u);
    z8_nf_ptp_put32(hil_ping + 4u, 0u);
    uint8_t out[NF_PTP_PAYLOAD];
    uint32_t olen = sizeof(out);

#ifdef Z8_USB_DEBUG_READ_ONLY
    assert(z8_nf_ptp_bulk_write(&p, session, 0u, sizeof(chunk), crc, chunk) == NF_PTP_UNSUPPORTED);
    assert(rpc_roundtrip(&p, session, 40u, NF_PTP_OP_HIL_CTRL, hil_ping, sizeof(hil_ping), out, &olen) == NF_PTP_UNSUPPORTED);
#else
    /* No file open yet -> CLOSED; wrong session -> STALE */
    assert(z8_nf_ptp_bulk_write(&p, session ^ 1u, 0u, sizeof(chunk), crc, chunk) == NF_PTP_STALE);
    assert(z8_nf_ptp_bulk_write(&p, session, 0u, sizeof(chunk), crc, chunk) == NF_PTP_CLOSED);
    /* OP_HIL_CTRL PING succeeds and returns 96 B */
    assert(rpc_roundtrip(&p, session, 40u, NF_PTP_OP_HIL_CTRL, hil_ping, sizeof(hil_ping), out, &olen) == NF_PTP_OK);
    assert(olen == 96u);
    assert(memcmp(out, "HIL1", 4u) == 0);
#endif

    free(buf);
}

static void test_extend_operations(void) {
    uint8_t in[16];
    memset(in, 0, sizeof(in));
    z8_nf_ptp_put32(in, 2u);
    in[4] = 0x01u; in[5] = 0x10u; /* 0x1001 */
    in[6] = 0x02u; in[7] = 0x10u; /* 0x1002 */

    uint8_t out[64];
    uint32_t total = z8_nf_ptp_extend_operations(out, sizeof(out), in, 8u);
#ifdef Z8_USB_DEBUG_READ_ONLY
    uint32_t expected_added = 5u; /* 0x95E0..0x95E3 + 0x95E5 (no 0x95E4 bulk write) */
#else
    uint32_t expected_added = NF_PTP_OP_COUNT; /* 0x95E0..0x95E5 */
#endif
    assert(total == 4u + (2u + expected_added) * 2u);
    assert(z8_nf_ptp_get32(out) == 2u + expected_added);

    int has_95e4 = 0, has_95e5 = 0;
    for (uint32_t i = 0u; i < 2u + expected_added; ++i) {
        uint16_t op = (uint16_t)(out[4u + i * 2u] | ((uint16_t)out[5u + i * 2u] << 8u));
        if (op == NF_PTP_BULK_WRITE) has_95e4 = 1;
        if (op == NF_PTP_BULK_READ) has_95e5 = 1;
    }
    assert(has_95e5 == 1);
#ifdef Z8_USB_DEBUG_READ_ONLY
    assert(has_95e4 == 0);
#else
    assert(has_95e4 == 1);
#endif

    /* Calling again is idempotent (no duplicate opcodes) */
    uint8_t out2[64];
    uint32_t total2 = z8_nf_ptp_extend_operations(out2, sizeof(out2), out, total);
    assert(total2 == total);
    assert(z8_nf_ptp_get32(out2) == 2u + expected_added);
}

int main(void) {
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    z8_nf_host_ctrl.magic = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.boot_phase = Z8_NF_BOOT_ACTIVE;
    z8_nf_host_ctrl.safe_bypass = 0u;
    z8_nf_ptp_host_set_hooks(fake_reader, UINT32_C(0x01031200), 1);

    test_hello_and_basic_ops();
    test_rtos_monitor_strict_readonly();
    test_bulk_read_and_write_modes();
    test_extend_operations();

#ifdef Z8_USB_DEBUG_READ_ONLY
    printf("test_nf_ptp_ro_host: ALL PASSED\n");
#else
    printf("test_nf_ptp_host: ALL PASSED\n");
#endif
    return 0;
}
