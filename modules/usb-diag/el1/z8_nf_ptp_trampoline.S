/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C 3.11 original 16-byte preimage trampolines for the 3 stock USB PTP
 * hook sites:
 *   - 0x407dea74 : lookup     (opcode -> 64-byte descriptor)
 *   - 0x407dd4a0 : session    (session open/close notification)
 *   - 0x40356a74 : operations (GetDeviceInfo operations array builder)
 *
 * Pure scalar instructions only (no literal pools in executable text).
 */
.section .text.ptp_tramp, "ax", %progbits
.balign 4

.global z8_nf_ptp_original_lookup
.type z8_nf_ptp_original_lookup, %function
z8_nf_ptp_original_lookup:
    /* Stock C 3.11 0x407dea74..0x407dea83 (mov/movk x9, #0xa047ce4e0) */
    .byte 0x09,0x9c,0x9c,0xd2, 0x89,0x8f,0xa0,0xf2, 0x49,0x01,0xc0,0xf2, 0x09,0x00,0xe0,0xf2
    movz x16, #0xea84
    movk x16, #0x407d, lsl #16
    br   x16

.global z8_nf_ptp_original_session
.type z8_nf_ptp_original_session, %function
z8_nf_ptp_original_session:
    /* Stock C 3.11 0x407dd4a0..0x407dd4af (mov/movk x8, #0xa047ce474) */
    .byte 0x88,0x8e,0x9c,0xd2, 0x88,0x8f,0xa0,0xf2, 0x48,0x01,0xc0,0xf2, 0x08,0x00,0xe0,0xf2
    movz x16, #0xd4b0
    movk x16, #0x407d, lsl #16
    br   x16

.global z8_nf_ptp_original_operations
.type z8_nf_ptp_original_operations, %function
z8_nf_ptp_original_operations:
    /* Stock C 3.11 0x40356a74..0x40356a83 (prologue str/stp/mov) */
    .byte 0xf6,0x0f,0x1d,0xf8, 0xf5,0x53,0x01,0xa9, 0xf3,0x7b,0x02,0xa9, 0xf3,0x03,0x02,0xaa
    movz x16, #0x6a84
    movk x16, #0x4035, lsl #16
    br   x16
