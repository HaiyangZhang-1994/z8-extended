/* SPDX-License-Identifier: GPL-3.0-only */
/* Entries of modules/burst-focus.  x18 is kept, as everywhere in the stock firmware. */
        .macro ENTRY name
        .section .text.\name, "ax", %progbits
        .globl \name
        .type \name, %function
        .p2align 2
\name:
        .endm

        .macro GOTO target
        movz x16, #(\target & 0xFFFF)
        movk x16, #(\target >> 16), lsl #16
        br x16
        .endm

/* Every caller-saved register but x16 and x17 is as before; then the stock function runs. */
        .macro BEFORE name, call, stock
        ENTRY \name
        stp x29, x30, [sp, #-160]!
        stp x0, x1, [sp, #16]
        stp x2, x3, [sp, #32]
        stp x4, x5, [sp, #48]
        stp x6, x7, [sp, #64]
        stp x8, x9, [sp, #80]
        stp x10, x11, [sp, #96]
        stp x12, x13, [sp, #112]
        stp x14, x15, [sp, #128]
        str x18, [sp, #144]
        bl \call
        ldp x0, x1, [sp, #16]
        ldp x2, x3, [sp, #32]
        ldp x4, x5, [sp, #48]
        ldp x6, x7, [sp, #64]
        ldp x8, x9, [sp, #80]
        ldp x10, x11, [sp, #96]
        ldp x12, x13, [sp, #112]
        ldp x14, x15, [sp, #128]
        ldr x18, [sp, #144]
        ldp x29, x30, [sp], #160
        GOTO \stock
        .endm

        BEFORE bf_lines_entry, bf_lines, 0x40E2BB00
        BEFORE bf_done_entry, bf_done, 0x40C7C778

/* 0x410FA1BC, x0 = frame. */
        ENTRY bf_detection_entry
        stp x29, x30, [sp, #-32]!
        str x18, [sp, #16]
        bl bf_detection
        ldr x18, [sp, #16]
        ldp x29, x30, [sp], #32
        ret

/* 0x40DABAA0, w21 = how many parts the frame has, [sp, #0x120] = where they are. */
        ENTRY bf_arrival_entry
        and w0, w21, #0xFFFF
        add x1, sp, #0x120
        stp x29, x30, [sp, #-32]!
        str x18, [sp, #16]
        bl bf_arrival
        ldr x18, [sp, #16]
        ldp x29, x30, [sp], #32
        ret
