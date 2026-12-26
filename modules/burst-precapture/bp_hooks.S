/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Entries of the CL / CH pre-capture hooks.  Each one stands for a stock call (or
 * its address), keeps what that call keeps, and x18.
 *
 * live_shutter_prepare_entry / live_shutter_fire_entry are the live-photo
 * module's hooks on the same two calls: they run behind ours.
 */
        .macro ENTRY name
        .section .text.\name, "ax", %progbits
        .globl \name
        .type \name, %function
        .p2align 2
\name:
        .endm

        .macro CALL function            /* x18 kept, x0..x7 passed on */
        stp x29, x30, [sp, #-32]!
        str x18, [sp, #16]
        bl \function
        ldr x18, [sp, #16]
        ldp x29, x30, [sp], #32
        .endm

        .macro SAVE
        stp x29, x30, [sp, #-112]!
        stp x0, x1, [sp, #16]
        stp x2, x3, [sp, #32]
        stp x4, x5, [sp, #48]
        stp x6, x7, [sp, #64]
        stp x8, x18, [sp, #80]
        .endm

        .macro RESTORE
        ldp x0, x1, [sp, #16]
        ldp x2, x3, [sp, #32]
        ldp x4, x5, [sp, #48]
        ldp x6, x7, [sp, #64]
        ldp x8, x18, [sp, #80]
        ldp x29, x30, [sp], #112
        .endm

        .macro GOTO address
        movz x16, #(\address & 0xFFFF)
        movk x16, #(\address >> 16), lsl #16
        br x16
        .endm

        .macro THUNK name, function
        ENTRY \name
        CALL \function
        ret
        .endm

        THUNK bp_line_entry, bp_line
        THUNK bp_tick_entry, bp_tick
        THUNK bp_submit_entry, bp_submit
        THUNK bp_icon_entry, bp_icon

/* 0x40EA97D0, x0 = context.  Hold leaves the ready function through its end
 * with "not ready" in w21, which that function has saved. */
        ENTRY bp_gate_entry
        CALL bp_gate
        cmp w0, #2
        b.eq 1f
        ret
1:      mov w21, #1
        GOTO 0x40EA9810

/* 0x40D16CD4, x0 = engine, w1 = event, x21 = the job's list node, x23 = list. */
        ENTRY bp_repost_entry
        mov x2, x21
        mov x3, x23
        CALL bp_repost
        ret

/* The capture state control's event handler, x0 = event. */
        ENTRY bp_event_entry
        SAVE
        bl bp_event
        RESTORE
        GOTO 0x40FA884C

/* 0x40FDB660, the read of d2 when a burst starts. */
        ENTRY bp_max_shots_entry
        stp x29, x30, [sp, #-32]!
        str x18, [sp, #16]
        movz x16, #0x2C84
        movk x16, #0x4101, lsl #16
        blr x16
        bl bp_max_shots
        ldr x18, [sp, #16]
        ldp x29, x30, [sp], #32
        ret

/* The sound of every photo, x0 = its record (+8: audible). */
        ENTRY bp_shot_entry
        SAVE
        bl bp_shot_sound
        mov w16, w0
        RESTORE
        cmp w16, #1
        b.lo 1f
        b.eq 2f
        cmp w16, #2
        b.eq 3f
        ret                             /* nothing */
2:      strb wzr, [x0, #8]              /* silent */
1:      b live_shutter_prepare_entry
3:      mov w0, wzr                     /* the end of the burst instead */
        GOTO 0x40F9CD54

        ENTRY bp_end_entry
        SAVE
        bl bp_end_sound
        mov w16, w0
        RESTORE
        mov w0, w16
        b live_shutter_fire_entry

        ENTRY bp_dark_entry
        SAVE
        bl bp_shot_dark
        mov w16, w0
        RESTORE
        cbz w16, 1f
        mov w0, wzr
        ret
1:      GOTO 0x40F9B780

/* [sp, #8]: return address of the stock function that asks. */
        ENTRY bp_area_entry
        ldr x0, [sp, #8]
        CALL bp_area_busy
        ret

        ENTRY bp_key_entry
        mov w1, wzr
        b 1f
        .globl bp_button_entry
        .type bp_button_entry, %function
bp_button_entry:                       /* w21 = the button's function */
        mov w1, w21
1:      CALL bp_button
        cmp w0, #2
        b.eq 2f
        GOTO 0x40D4DF58
2:      mov w0, wzr
        ret

        ENTRY bp_photo_end_entry
        stp x29, x30, [sp, #-32]!
        stp x0, x18, [sp, #16]
        bl bp_photo_end
        ldp x0, x18, [sp, #16]
        ldp x29, x30, [sp], #32
        GOTO 0x40FBDD38

/* ldr x8, [x19, #0x90] at 0x4103A75C and 0x4103B2D8: a picture without data is
 * no picture (x8 = 0), as the code behind expects: one whose photo the gate has
 * dropped.  Stock until the first session (S->t_start).  x9 is free at both. */
        ENTRY bp_picture_entry
        ldr x8, [x19, #0x90]
        cbz x8, 1f
        movz x9, #0xD088
        movk x9, #0x1171, lsl #16
        movk x9, #0xA, lsl #32
        ldr x9, [x9]
        cbz x9, 1f
        ldr x9, [x8, #8]
        cmp x9, #0
        csel x8, x8, xzr, ne
1:      ret
