/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1) Hook Site B1 Trampoline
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

/* Patch Site: ROM VA 0x40DFF990 (orig insn 0x9411EBDC = bl #0x4127A900)
 *   - Runs synchronously on AfService thread immediately after memcpy(0x0A037D3D50, 0x0A037D68B8, 0x2B68)
 *   - Syncs post-B1 Tiny-Eye Floor (14x14 CV -> ~301x301 sensor px >= 0xC0) & B1 eye/veto overrides
 *     directly into L4 (0x0A037D3D60) with 0% OSD, 0% SubjectDb KLT, and 0% SS_STATE+0x1B38 side effects.
 */
    .section .reserve_slot_a.z8_hook_l4_copy_trampoline, "ax", %progbits
    .align 2
    .global z8_hook_l4_copy_trampoline
    .type z8_hook_l4_copy_trampoline, %function

z8_hook_l4_copy_trampoline:
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp

    movz    x16, #0xa900
    movk    x16, #0x4127, lsl #16
    blr     x16

    bl      z8_l4_post_copy_sync

    ldp     x29, x30, [sp], #16
    ret

    .size z8_hook_l4_copy_trampoline, . - z8_hook_l4_copy_trampoline
