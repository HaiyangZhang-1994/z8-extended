/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1) Hook Site B1 Trampoline
 *
 * Patch Site: ROM VA 0x410EDCDC (orig insn 0x94006A6A = bl #0x41108684)
 *   - Runs immediately after 0x410FA878 packs 0x1D28 B 0x04150002 AF packet
 *   - Runs BEFORE 0x41108684 caches pkt, BEFORE 0x410EDCF0 dispatches 0x04150002 to AfService,
 *     and 100% BEFORE independent 0x410EDD38 OSD 0x04150003 packing!
 *   - Entry contract: X0 = z8_af_subject_packet_t *pkt (== callee-saved X21).
 *   - Pure ARMv8.0-A Cortex-A53: 0 literal pools, 0 FP/SIMD, 36 bytes total.
 */
    .section .text.z8_hook_b1_trampoline, "ax", %progbits
    .align 2
    .global z8_hook_b1_trampoline
    .type z8_hook_b1_trampoline, %function

z8_hook_b1_trampoline:
    stp     x29, x30, [sp, #-32]!
    mov     x29, sp
    str     x0, [sp, #16]

    bl      z8_hook_b1_on_af_packet

    ldr     x0, [sp, #16]
    ldp     x29, x30, [sp], #32
    movz    x16, #0x8684
    movk    x16, #0x4110, lsl #16
    br      x16

    .size z8_hook_b1_trampoline, . - z8_hook_b1_trampoline
