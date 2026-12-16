/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan unit test suite for z8_nf_ptp.c (Pure-EL1 Read-Only USB PTP).
 */
#define V71R7_HOST_TEST 1
#include "z8_nf_ptp.h"
#include "z8_nf_shared.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

Z8NfControlState z8_nf_host_ctrl;

static uint8_t g_fake_dram[4096];
static uint8_t g_fake_rom[256];

static int fake_reader(uint64_t address, uint32_t count, uint8_t *out) {
    if (address >= UINT64_C(0xA1171B000) && address + count <= UINT64_C(0xA1171B000) + sizeof(g_fake_dram)) {
        memcpy(out, g_fake_dram + (address - UINT64_C(0xA1171B000)), count);
        return 1;
    }
    if (address >= UINT64_C(0x401FE000) && address + count <= UINT64_C(0x401FE000) + sizeof(g_fake_rom)) {
        memcpy(out, g_fake_rom + (address - UINT64_C(0x401FE000)), count);
        return 1;
    }
    return 0;
}

static uint32_t build_req(uint8_t *frame, uint64_t session, uint32_t req_id,
                          uint16_t op, const uint8_t *payload, uint32_t n) {
    memset(frame, 0, NF_PTP_HEADER);
    memcpy(frame, "FXP2", 4u);
    frame[4] = NF_PTP_VERSION;
    frame[5] = 0u;
    frame[6] = (uint8_t)(op & 0xffu);
    frame[7] = (uint8_t)(op >> 8u);
    z8_nf_ptp_put64(frame + 8u, session);
    z8_nf_ptp_put32(frame + 16u, req_id);
    z8_nf_ptp_put32(frame + 20u, n);
    z8_nf_ptp_put32(frame + 24u, 0u);
    if (n && payload) memcpy(frame + NF_PTP_HEADER, payload, n);
    z8_nf_ptp_put32(frame + 28u, z8_nf_ptp_crc32(frame, NF_PTP_HEADER + n));
    return NF_PTP_HEADER + n;
}

static uint32_t rpc(Z8NfPtp *p, uint64_t session, uint32_t req_id, uint16_t op,
                    const uint8_t *in, uint32_t in_n, uint8_t *out, uint32_t *out_n) {
    uint8_t req[NF_PTP_FRAME];
    uint32_t rlen = build_req(req, session, req_id, op, in, in_n);
    assert(z8_nf_ptp_submit(p, req, rlen) == NF_PTP_OK);
    assert(z8_nf_ptp_poll_state(p) == NF_PTP_OK);
    uint8_t resp[NF_PTP_FRAME];
    uint32_t got = 0u;
    assert(z8_nf_ptp_fetch(p, session, req_id, 0u, resp, sizeof(resp), &got) == NF_PTP_OK);
    assert(got >= NF_PTP_HEADER);
    assert(memcmp(resp, "FXP2", 4u) == 0);
    assert(z8_nf_ptp_get32(resp + 28u) == z8_nf_ptp_crc32(resp, got));
    uint32_t status = z8_nf_ptp_get32(resp + 24u);
    assert((status & UINT32_C(0x80000000)) != 0u);
    uint32_t pay_len = z8_nf_ptp_get32(resp + 20u);
    assert(pay_len == got - NF_PTP_HEADER);
    if (out && out_n) {
        assert(pay_len <= *out_n);
        if (pay_len) memcpy(out, resp + NF_PTP_HEADER, pay_len);
        *out_n = pay_len;
    }
    return status & UINT32_C(0x7fffffff);
}

int main(void) {
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    z8_nf_host_ctrl.magic = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.boot_phase = Z8_NF_BOOT_ACTIVE;
    z8_nf_host_ctrl.safe_bypass = 0u;
    for (uint32_t i = 0u; i < sizeof(g_fake_dram); ++i) g_fake_dram[i] = (uint8_t)(i ^ 0x5au);
    for (uint32_t i = 0u; i < sizeof(g_fake_rom); ++i)  g_fake_rom[i]  = (uint8_t)(0xa5u - i);
    z8_nf_ptp_put32(g_fake_rom + 0x60u, UINT32_C(0x01dead23));
    z8_nf_ptp_host_set_hooks(fake_reader, UINT32_C(0x01dead23), 1);

    Z8NfPtp ptp;
    z8_nf_ptp_init(&ptp);

    /* 1. Disabled before enable */
    uint8_t hello[64];
    assert(z8_nf_ptp_hello(&ptp, hello) == NF_PTP_CLOSED);

    /* 2. Enable + HELLO handshake */
    z8_nf_ptp_enable(&ptp, 1);
    assert(z8_nf_ptp_hello(&ptp, hello) == NF_PTP_OK);
    assert(memcmp(hello, "FXP2", 4u) == 0);
    assert(z8_nf_ptp_get32(hello + 4u) == 2u);
    uint64_t sess = z8_nf_ptp_get64(hello + 8u);
    assert(sess != 0u);
    assert(z8_nf_ptp_get32(hello + 16u) == 1024u);
    assert(z8_nf_ptp_get32(hello + 20u) == NF_PTP_CAPS);
    assert(z8_nf_ptp_get32(hello + 24u) == 311u);
    assert(z8_nf_ptp_get32(hello + 28u) == 1u);
    assert(z8_nf_ptp_get32(hello + 32u) == 0u); /* No Linux backend */
    assert(z8_nf_ptp_get32(hello + 36u) == NF_PTP_FLAG_CONTROL); /* bit0=0 read-only */
    assert(strcmp((const char *)(hello + 40u), "Nikon Z8") == 0);

    uint32_t rid = 1u;
    uint8_t out[NF_PTP_PAYLOAD];
    uint32_t n;

    /* 3. IDENTITY (op 9) conforms strictly to ptp_identity.py */
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_IDENTITY, NULL, 0u, out, &n) == NF_PTP_OK);
    assert(n == 256u && memcmp(out, "FXI1", 4u) == 0);
    assert(z8_nf_ptp_get32(out + 4u) == 1u && z8_nf_ptp_get32(out + 8u) == 256u);
    assert(z8_nf_ptp_get32(out + 28u) == NF_PTP_CAPS);
    assert(z8_nf_ptp_get32(out + 32u) == 311u);
    assert(z8_nf_ptp_get32(out + 40u) == (NF_PTP_FLAG_BUILD_ID | NF_PTP_FLAG_CONTROL));
    assert(z8_nf_ptp_get32(out + 128u) == UINT32_C(0x01dead23));
    assert(strcmp((const char *)(out + 160u), "Nikon Z8") == 0);
    assert(strcmp((const char *)(out + 208u), "C 3.11") == 0);
    for (uint32_t i = 44u; i < 64u; ++i) assert(out[i] == 0u);
    for (uint32_t i = 240u; i < 256u; ++i) assert(out[i] == 0u);

    /* 4. STATUS (op 1) & ECHO (op 2) */
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_STATUS, NULL, 0u, out, &n) == NF_PTP_OK);
    assert(n == 32u && z8_nf_ptp_get32(out) == 311u && z8_nf_ptp_get32(out + 4u) == 1u);
    assert(z8_nf_ptp_get32(out + 12u) == UINT32_C(0x01dead23));
    assert(z8_nf_ptp_get32(out + 28u) == Z8_NF_CTRL_MAGIC);

    const char msg[] = "Z8-NF-RO-DIAG";
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_ECHO, (const uint8_t *)msg, 13u, out, &n) == NF_PTP_OK);
    assert(n == 13u && memcmp(out, msg, 13u) == 0);

    /* 5. RTOS_MONITOR subop 0 (registers) */
    uint8_t sub0[4];
    z8_nf_ptp_put32(sub0, 0u);
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, sub0, 4u, out, &n) == NF_PTP_OK);
    assert(n == 96u && memcmp(out, "FXT1", 4u) == 0 && z8_nf_ptp_get32(out + 8u) == 1u);

    /* 6. RTOS_MONITOR subop 2 (bounded DRAM & ROM read) */
    uint8_t rd_req[16];
    z8_nf_ptp_put32(rd_req, 2u);
    z8_nf_ptp_put64(rd_req + 4u, UINT64_C(0xA1171B000));
    z8_nf_ptp_put32(rd_req + 12u, 256u);
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, rd_req, 16u, out, &n) == NF_PTP_OK);
    assert(n == 256u && memcmp(out, g_fake_dram, 256u) == 0);

    z8_nf_ptp_put64(rd_req + 4u, UINT64_C(0x401FE060));
    z8_nf_ptp_put32(rd_req + 12u, 4u);
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, rd_req, 16u, out, &n) == NF_PTP_OK);
    assert(n == 4u && z8_nf_ptp_get32(out) == UINT32_C(0x01dead23));

    /* 7. STRICT SECURITY DENIALS: MMIO, out-of-range, wraparound, write, translate, shell, Linux! */
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0x00000000), 4u));
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0x3FFFFFFF), 4u));
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0x50000000), 4u));
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0xF0000000), 4u));
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0x9FFFFFFFC), 8u));
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0xA3FFFFFFC), 8u));
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0xA1171B000), 0u));
    assert(!z8_nf_ptp_read_allowed(UINT64_C(0xA1171B000), 1009u));
    assert(!z8_nf_ptp_read_allowed(UINT64_MAX - 2u, 8u));
    assert(z8_nf_ptp_read_allowed(UINT64_C(0xA3FFFFFC0), 64u));
    assert(z8_nf_ptp_read_allowed(UINT64_C(0x4FFFFFC0), 64u));

    /* MMIO read rejected via RPC */
    z8_nf_ptp_put32(rd_req, 2u);
    z8_nf_ptp_put64(rd_req + 4u, UINT64_C(0x15431000));
    z8_nf_ptp_put32(rd_req + 12u, 4u);
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, rd_req, 16u, out, &n) == NF_PTP_ARGUMENT);
    assert(n == 0u);

    /* Subop 1 (translate / AT) rejected */
    uint8_t tr_req[16];
    z8_nf_ptp_put32(tr_req, 1u);
    z8_nf_ptp_put64(tr_req + 4u, UINT64_C(0xA1171B000));
    z8_nf_ptp_put32(tr_req + 12u, 0u);
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, tr_req, 16u, out, &n) == NF_PTP_UNSUPPORTED);

    /* Subop 3 (RAM WRITE) strictly rejected! */
    uint8_t wr_req[20];
    z8_nf_ptp_put32(wr_req, 3u);
    z8_nf_ptp_put64(wr_req + 4u, UINT64_C(0xA1171B000));
    z8_nf_ptp_put32(wr_req + 12u, 4u);
    z8_nf_ptp_put32(wr_req + 16u, UINT32_C(0xDEADBEEF));
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, wr_req, 20u, out, &n) == NF_PTP_UNSUPPORTED);

    /* Subop 4/5 (RTOS shell/call) strictly rejected! */
    uint8_t sh_req[4];
    z8_nf_ptp_put32(sh_req, 4u);
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, sh_req, 4u, out, &n) == NF_PTP_UNSUPPORTED);
    z8_nf_ptp_put32(sh_req, 5u);
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, NF_PTP_OP_RTOS_MONITOR, sh_req, 4u, out, &n) == NF_PTP_UNSUPPORTED);

    /* Op 6 (Linux bridge) strictly rejected! */
    n = sizeof(out);
    assert(rpc(&ptp, sess, rid++, 6u, NULL, 0u, out, &n) == NF_PTP_UNSUPPORTED);

    /* 8. CONTROL (inspect + release) & Disconnect invalidates session */
    uint8_t ctl[NF_PTP_CONTROL_BYTES];
    assert(z8_nf_ptp_control(&ptp, sess, rid - 1u, NF_PTP_CTL_STATUS, ctl) == NF_PTP_OK);
    assert(memcmp(ctl, "FXC1", 4u) == 0 && z8_nf_ptp_get32(ctl + 12u) == NF_PTP_JOB_DONE);
    assert(z8_nf_ptp_control(&ptp, sess, rid - 1u, NF_PTP_CTL_RELEASE, ctl) == NF_PTP_OK);
    assert(z8_nf_ptp_get32(ctl + 12u) == NF_PTP_JOB_RELEASED);

    z8_nf_ptp_disconnect(&ptp);
    assert(z8_nf_ptp_control(&ptp, sess, rid - 1u, NF_PTP_CTL_STATUS, ctl) == NF_PTP_STALE);

    /* 9. GetDeviceInfo operations table extender */
    uint8_t ops_in[12], ops_out[32];
    z8_nf_ptp_put32(ops_in, 3u);
    ops_in[4] = 0x01; ops_in[5] = 0x10;
    ops_in[6] = 0x02; ops_in[7] = 0x10;
    ops_in[8] = 0xe0; ops_in[9] = 0x95; /* 0x95e0 already present -> should append only 3 */
    uint32_t ext_n = z8_nf_ptp_extend_operations(ops_out, sizeof(ops_out), ops_in, 10u);
    assert(ext_n == 4u + 6u * 2u);
    assert(z8_nf_ptp_get32(ops_out) == 6u);
    assert(ops_out[10] == 0xe1 && ops_out[11] == 0x95);
    assert(ops_out[12] == 0xe2 && ops_out[13] == 0x95);
    assert(ops_out[14] == 0xe3 && ops_out[15] == 0x95);

    printf("test_nf_ptp_host: ALL 9 SUITES PASSED (0 ASan/UBSan issues)\n");
    return 0;
}
