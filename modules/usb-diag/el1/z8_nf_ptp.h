/* SPDX-License-Identifier: MIT
 * Nikon Z8 C3.11 Zero-Fenestra Standalone Read-Only USB PTP Diagnostic Responder.
 *
 * Strictly pure-EL1, read-only diagnostics compatible with FXP2 / Windows WPD /
 * PyUSB host probes:
 *   - 3 stock Z8 C3.11 USB PTP hook sites ONLY (0x407dea74 / 0x407dd4a0 / 0x40356a74)
 *   - ZERO Fenestra Core, ZERO .wlm, ZERO Linux bridge, ZERO RTOS shell, ZERO RAM write
 *   - Read-only RTOS monitor (registers + strictly bounded DRAM/ROM reads ONLY)
 *   - ZERO writable .data/.bss globals; heap state allocated lazily ONLY when active
 *     (0 bytes allocated under No-Card / SAFE.FLAG Safe Bypass!)
 *   - ZERO frame buffers on task stack (work_in/work_out live inside heap Z8NfPtp)
 */
#ifndef Z8_NF_PTP_H
#define Z8_NF_PTP_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

/* Vendor PTP opcodes (wire-compatible with FXP2 / WinLab WPD / PyUSB clients). */
#define NF_PTP_HELLO          0x95e0u
#define NF_PTP_SUBMIT         0x95e1u
#define NF_PTP_FETCH          0x95e2u
#define NF_PTP_CONTROL        0x95e3u

#define NF_PTP_VERSION        2u
#define NF_PTP_HEADER         32u
#define NF_PTP_PAYLOAD        1024u
#define NF_PTP_FRAME          (NF_PTP_HEADER + NF_PTP_PAYLOAD)
#define NF_PTP_CONTROL_BYTES  32u
#define NF_PTP_IDENTITY_BYTES 256u
#define NF_PTP_READ_MAX       1008u

/* Flags: bit 0 (privileged RAM write) intentionally 0 (read-only);
 * bit 1 = build identity present; bit 2 = out-of-band job control. */
#define NF_PTP_FLAG_BUILD_ID  2u
#define NF_PTP_FLAG_CONTROL   4u

enum {
    NF_PTP_OK          = 0u,
    NF_PTP_ARGUMENT    = 1u,
    NF_PTP_CLOSED      = 2u,
    NF_PTP_STALE       = 3u,
    NF_PTP_BUSY        = 4u,
    NF_PTP_UNSUPPORTED = 5u,
    NF_PTP_INTEGRITY   = 6u
};

enum {
    NF_PTP_OP_STATUS       = 1u,
    NF_PTP_OP_ECHO         = 2u,
    NF_PTP_OP_RTOS_MONITOR = 7u,
    NF_PTP_OP_IDENTITY     = 9u,
    NF_PTP_OP_HIL_CTRL     = 10u
};

/* Advertised capabilities: STATUS | ECHO | RTOS_MONITOR(RO) | IDENTITY (+ HIL_CTRL on r112+). */
#if !defined(V71R7_HOST_TEST) || defined(Z8_HIL_HOST_TEST)
#define NF_PTP_CAPS ((1u << (NF_PTP_OP_STATUS - 1u)) |       \
                     (1u << (NF_PTP_OP_ECHO - 1u)) |         \
                     (1u << (NF_PTP_OP_RTOS_MONITOR - 1u)) | \
                     (1u << (NF_PTP_OP_IDENTITY - 1u)) |     \
                     (1u << (NF_PTP_OP_HIL_CTRL - 1u)))
#else
#define NF_PTP_CAPS ((1u << (NF_PTP_OP_STATUS - 1u)) |       \
                     (1u << (NF_PTP_OP_ECHO - 1u)) |         \
                     (1u << (NF_PTP_OP_RTOS_MONITOR - 1u)) | \
                     (1u << (NF_PTP_OP_IDENTITY - 1u)))
#endif

enum {
    NF_PTP_JOB_IDLE      = 0u,
    NF_PTP_JOB_QUEUED    = 1u,
    NF_PTP_JOB_RUNNING   = 2u,
    NF_PTP_JOB_DONE      = 3u,
    NF_PTP_JOB_CANCELLED = 4u,
    NF_PTP_JOB_RELEASED  = 5u
};

enum {
    NF_PTP_CTL_STATUS  = 0u,
    NF_PTP_CTL_CANCEL  = 1u,
    NF_PTP_CTL_RELEASE = 2u
};

/* Nikon Z8 C3.11 64-byte native PTP command descriptor ABI. */
typedef struct Z8NfPtpDescriptor Z8NfPtpDescriptor;
struct Z8NfPtpDescriptor {
    uint32_t opcode;
    uint32_t direction;
    uint64_t flags;
    uint64_t reserved16;
    uint64_t reserved24;
    uint32_t (*buffer)(const Z8NfPtpDescriptor *, const uint8_t *, uint8_t **, uint32_t *);
    uint32_t (*preflight)(const Z8NfPtpDescriptor *, const uint8_t *);
    uint32_t (*execute)(const Z8NfPtpDescriptor *, const uint8_t *);
    void (*finish)(void);
};
_Static_assert(sizeof(Z8NfPtpDescriptor) == 64u, "native PTP descriptor ABI size");
_Static_assert(offsetof(Z8NfPtpDescriptor, execute) == 48u, "native PTP execute offset");

#define Z8_NF_PTP_MAGIC UINT32_C(0x5054504E) /* 'NPTP' */

/* Heap-allocated transport + worker scratch state (anchored at FxRegistry->spare[2]). */
typedef struct {
    uint32_t magic;
    uint32_t bytes;
    _Atomic uint32_t enabled;
    _Atomic uint32_t generation;
    _Atomic uint32_t locked;
    _Atomic uint32_t completed;
    uint32_t observed_generation;
    uint32_t session_sequence;
    uint32_t job;
    uint32_t request_id;
    uint32_t request_bytes;
    uint32_t cancel_requested;
    uint64_t session;
    uint32_t response_bytes;
    uint32_t executions;
    uint32_t rejected;
    uint32_t discarded;
    uint32_t completion_generation;
    uint32_t completion_bytes;
    _Atomic uint64_t backend_session;
    uint8_t request[NF_PTP_FRAME];
    uint8_t response[NF_PTP_FRAME];
    uint8_t completion[NF_PTP_FRAME];
    uint8_t work_in[NF_PTP_FRAME];
    uint8_t work_out[NF_PTP_FRAME];
} Z8NfPtp;

/* Pure portable transport & read-only backend API (unit-tested on host + bare-metal). */
uint32_t z8_nf_ptp_crc32(const uint8_t *p, uint32_t bytes);
uint32_t z8_nf_ptp_get32(const uint8_t *p);
uint64_t z8_nf_ptp_get64(const uint8_t *p);
void     z8_nf_ptp_put32(uint8_t *p, uint32_t v);
void     z8_nf_ptp_put64(uint8_t *p, uint64_t v);

void     z8_nf_ptp_init(Z8NfPtp *p);
void     z8_nf_ptp_disconnect(Z8NfPtp *p);
void     z8_nf_ptp_enable(Z8NfPtp *p, int enable);
uint32_t z8_nf_ptp_hello(Z8NfPtp *p, uint8_t out[64]);
uint32_t z8_nf_ptp_submit(Z8NfPtp *p, const uint8_t *in, uint32_t bytes);
uint32_t z8_nf_ptp_fetch(Z8NfPtp *p, uint64_t session, uint32_t id, uint32_t offset,
                         uint8_t *out, uint32_t capacity, uint32_t *bytes);
uint32_t z8_nf_ptp_control(Z8NfPtp *p, uint64_t session, uint32_t id, uint32_t action,
                           uint8_t out[NF_PTP_CONTROL_BYTES]);
uint32_t z8_nf_ptp_extend_operations(uint8_t *out, uint32_t capacity,
                                     const uint8_t *in, uint32_t input_bytes);
int      z8_nf_ptp_read_allowed(uint64_t address, uint32_t count);
uint32_t z8_nf_ptp_poll_state(Z8NfPtp *p);

/* Bare-metal Z8 C3.11 integration entry points. */
int      z8_nf_ptp_active(void);
void     z8_nf_ptp_poll(void);
void     z8_nf_ptp_quiesce(void);
uint32_t z8_nf_ptp_status_ui(uint32_t *executions_out);

/* 3 Stock Z8 C3.11 USB PTP ROM hook handlers (called via B from ROM). */
const Z8NfPtpDescriptor *z8_nf_ptp_lookup(uint32_t opcode);
void                     z8_nf_ptp_session(uint32_t session);
uint32_t                 z8_nf_ptp_operations(uint8_t *out, uint32_t capacity,
                                              const uint8_t *operations);

#ifdef V71R7_HOST_TEST
/* Host test hooks for simulating bounded memory reads and EL1 sysregs. */
typedef int (*Z8NfPtpHostReadFn)(uint64_t address, uint32_t count, uint8_t *out);
void z8_nf_ptp_host_set_hooks(Z8NfPtpHostReadFn reader, uint32_t build_id, int active);
#endif

#endif /* Z8_NF_PTP_H */
