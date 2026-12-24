/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11) IPU Submit Gate: no job enters the IPU while the async loader writes a network into its live DRAM.
 *
 * Strictly zero FP/SIMD, zero LL-SC/atomics, zero stack traffic, pure scratch regs.
 * Placed in .face_vault.loader (0x40A14000..0x40A20000, ~2.6 MiB from 0x40C9A05C).
 *
 * Z8IpuGateBlock @ 0x0A11724F60 (Z8AiHubState + 0x360, 32 B):
 *   +0x00 u32 magic         ('L744' = 0x3434374C)
 *   +0x1C u16 commit_in_progress (1 = gate all 7 IPU submitters)
 *   +0x1E u16 blocked_submits
 */
    .section .face_vault.loader,"ax",%progbits
    .align 4

/* Patch 0x40c9a05c (`mov x8, #0xd8ec` entry of ipu_is_ready) -> `b z8_hook_ipu_is_ready`.
 * Covers ALL 7 IPU job-submission paths (0x40c88910, 0x40c88c08, 0x40c88ee4,
 * 0x40c89210, 0x40c899f8, 0x40c89d64, 0x40c8a0f0), each of which checks
 * `bl 0x40c9a05c; tbz w0, #0, <clean_abort>` before allocating or enqueuing.
 * Strictly zero FP/SIMD, zero LL-SC, zero stack traffic; uses only x8..x10 and w0. */
    .global z8_hook_ipu_is_ready
    .type   z8_hook_ipu_is_ready, %function
z8_hook_ipu_is_ready:
    movz    x8, #0x4f60
    movk    x8, #0x1172, lsl #16
    movk    x8, #0x000a, lsl #32

    ldr     w9, [x8, #0]
    movz    w10, #0x374c
    movk    w10, #0x3434, lsl #16
    cmp     w9, w10
    b.ne    .Lready_stock

    ldrh    w9, [x8, #28]           /* commit_in_progress (+0x1C) */
    cbz     w9, .Lready_stock

    ldrh    w9, [x8, #30]           /* blocked_submits (+0x1E) */
    add     w9, w9, #1
    strh    w9, [x8, #30]
    dsb     sy
    mov     w0, wzr                 /* return 0 = IPU busy/not ready */
    ret

.Lready_stock:
    movz    x8, #0xd8ec
    movk    x8, #0x02e8, lsl #16
    movk    x8, #0x000a, lsl #32
    ldrb    w0, [x8]
    ret
    .size z8_hook_ipu_is_ready, .-z8_hook_ipu_is_ready
