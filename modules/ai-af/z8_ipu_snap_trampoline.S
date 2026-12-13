/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Unified IPU Completion 1-Shot Snapshot Trampoline.
 *
 * Hook Site (Disassembly-Verified on z8-c311-main.bin):
 *   ROM VA:      0x40C997BC (file offset 0x00B397BC)
 *   Original:    0xD63F0380  (blr x28  ; invokes IPU request completion callback)
 *   Patched:     bl z8_ipu_snap_trampoline (direct +/-128 MiB BL into .ext_menu, zero veneer)
 *
 * Register contract at 0x40C997BC:
 *   w0  = 0 (status), x1 = x27 (callback context), x26 = IpuReq*, x28 = callback fn ptr
 *   x30 = 0x40C997C0 (set by BL instruction at 0x40C997BC!)
 *   MTX_IPUSVC (0x0A02E8D3F0) is UNLOCKED; consumer thread is still asleep on event flag.
 *
 * Hard Static Audit Compliance:
 *   - Disarmed fast path: exact 6 instructions, 0 stack ops, 0 spills (< 5 ns!)
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 literal pools, 0 writable sections, 0 tlbi/at/ttbr/eret
 */

    .section .text.entry, "ax", @progbits
    .align 2
    .global z8_ipu_snap_trampoline
    .type   z8_ipu_snap_trampoline, %function

z8_ipu_snap_trampoline:
    /* Ultra-fast 6-instruction disarmed check: hub->snap_armed @ 0x0A11724CC0 */
    movz    x16, #0x4cc0
    movk    x16, #0x1172, lsl #16
    movk    x16, #0x000a, lsl #32
    ldr     w17, [x16]
    cbnz    w17, .Lsnap_armed_slow
    br      x28

.Lsnap_armed_slow:
    /* Save caller-saved GP registers (x0..x18) + FP/LR (x29, x30): 22 regs = 176 B */
    sub     sp, sp, #176
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x29, [sp, #144]
    str     x30,      [sp, #160]
    add     x29, sp,  #144

    /* x26 holds completed IpuReq* (callee-saved across C call) */
    mov     x0, x26
    bl      z8_ipu_oneshot_hook_c

    /* Restore all caller-saved GP registers + original LR (x30 -> 0x40C997C0) */
    ldr     x30,      [sp, #160]
    ldp     x18, x29, [sp, #144]
    ldp     x16, x17, [sp, #128]
    ldp     x14, x15, [sp, #112]
    ldp     x12, x13, [sp, #96]
    ldp     x10, x11, [sp, #80]
    ldp     x8,  x9,  [sp, #64]
    ldp     x6,  x7,  [sp, #48]
    ldp     x4,  x5,  [sp, #32]
    ldp     x2,  x3,  [sp, #16]
    ldp     x0,  x1,  [sp, #0]
    add     sp, sp, #176

    /* Tail-branch to original IPU completion callback x28; returns to 0x40C997C0 */
    br      x28

    .size   z8_ipu_snap_trampoline, . - z8_ipu_snap_trampoline
