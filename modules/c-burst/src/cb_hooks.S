/* SPDX-License-Identifier: GPL-3.0-only
 * Entries of c-burst in the middle of stock functions. module.json lists the sites.
 *
 * Register audit of the stock image (C 3.11):
 *  - 0x40F80668 and 0x40F8067C are `blr x8`, so every caller-saved register is free after them. The entry
 *    makes the same call, and cb_flag() decides about its result in w0.
 *  - 0x40F99378 is `csel w9, w0, w20, ne` in a function with a frame, which saves x30 and calls again at
 *    0x40F99390. Until then the code reads w9 and x8 of the caller-saved registers. The next instruction
 *    compares, so NZCV is free.
 *    w23 is the room on the card there: 0x40F992DC has just cut ROOM to it.
 */
    .section .text.cb_hooks, "ax", %progbits
    .balign 4

    .global cb_flag_entry
    .type   cb_flag_entry, %function
cb_flag_entry:
    str  x30, [sp, #-16]!
    blr  x8
    bl   cb_flag
    ldr  x30, [sp], #16
    ret
    .size cb_flag_entry, . - cb_flag_entry

    .global cb_number_entry
    .type   cb_number_entry, %function
cb_number_entry:
    csel w1, w0, w20, ne            /* the replaced instruction */
    stp  x8, x30, [sp, #-16]!
    mov  w0, w20
    mov  w2, w23
    bl   cb_number
    mov  w9, w0
    ldp  x8, x30, [sp], #16
    ret
    .size cb_number_entry, . - cb_number_entry
