/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Entries of the C20 pre-capture hooks.  Each one stands for a stock call (or
 * its address), keeps what that call keeps, and x18.
 *
 * live_shutter_prepare_entry / live_shutter_fire_entry are the live-photo
 * module's hooks on the same two calls: they run behind ours.  c20_ui_next is
 * the target found at the UI's settings read when the image is built (stock,
 * or NFP's), given by the linker script.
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

        THUNK c20_line_entry, c20_line
        THUNK c20_tick_entry, c20_tick
        THUNK c20_submit_entry, c20_submit
        THUNK c20_icon_entry, c20_icon
        THUNK c20_speed_entry, c20_speed
        THUNK c20_batch_entry, c20_batch
        THUNK c20_dial_entry, c20_dial
        THUNK c20_dial_kind_entry, c20_dial_kind

/* 0x40EA97D0, x0 = context.  Hold leaves the ready function through its end
 * with "not ready" in w21, which that function has saved. */
        ENTRY c20_gate_entry
        CALL c20_gate
        cmp w0, #2
        b.eq 1f
        ret
1:      mov w21, #1
        GOTO 0x40EA9810

/* 0x40D16CD4, x0 = engine, w1 = event, x21 = the job's list node, x23 = list. */
        ENTRY c20_repost_entry
        mov x2, x21
        mov x3, x23
        CALL c20_repost
        ret

/* The capture state control's event handler, x0 = event. */
        ENTRY c20_event_entry
        SAVE
        bl c20_event
        RESTORE
        GOTO 0x40FA884C

        .macro KIND_ONLY
        movz w16, #0x010A
        movk w16, #0x0600, lsl #16
        cmp w0, w16
        .endm

        ENTRY c20_rule_entry
        KIND_ONLY
        b.eq 1f
        add w16, w16, #2                /* 0x0600010C, the same setting for other callers */
        cmp w0, w16
        b.eq 1f
        GOTO 0x410EA70C
1:      CALL c20_rule
        ret

        ENTRY c20_store_entry
        KIND_ONLY
        b.eq 1f
        GOTO 0x41015D6C
1:      CALL c20_store
        ret

        ENTRY c20_ui_entry
        KIND_ONLY
        b.eq 1f
        b c20_ui_next
1:      stp x29, x30, [sp, #-32]!
        str x18, [sp, #16]
        bl c20_ui_next
        bl c20_shown
        ldr x18, [sp, #16]
        ldp x29, x30, [sp], #32
        ret

/* The sound of every photo, x0 = its record (+8: audible). */
        ENTRY c20_shot_entry
        SAVE
        bl c20_shot_sound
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

        ENTRY c20_end_entry
        SAVE
        bl c20_end_sound
        mov w16, w0
        RESTORE
        mov w0, w16
        b live_shutter_fire_entry

        ENTRY c20_dark_entry
        SAVE
        bl c20_shot_dark
        mov w16, w0
        RESTORE
        cbz w16, 1f
        mov w0, wzr
        ret
1:      GOTO 0x40F9B780

/* [sp, #8]: return address of the stock function that asks. */
        ENTRY c20_area_entry
        ldr x0, [sp, #8]
        CALL c20_area_busy
        ret

        ENTRY c20_key_entry
        mov w1, wzr
        b 1f
        .globl c20_button_entry
        .type c20_button_entry, %function
c20_button_entry:                       /* w21 = the button's function */
        mov w1, w21
1:      CALL c20_button
        cmp w0, #2
        b.eq 2f
        GOTO 0x40D4DF58
2:      mov w0, wzr
        ret

        ENTRY c20_photo_end_entry
        stp x29, x30, [sp, #-32]!
        stp x0, x18, [sp, #16]
        bl c20_photo_end
        ldp x0, x18, [sp, #16]
        ldp x29, x30, [sp], #32
        GOTO 0x40FBDD38

/* ldr x8, [x19, #0x90] at 0x4103A75C and 0x4103B2D8: a picture without data is
 * no picture (x8 = 0), as the code behind expects.  x9 is free at both. */
        ENTRY c20_picture_entry
        ldr x8, [x19, #0x90]
        cbz x8, 1f
        ldr x9, [x8, #8]
        cmp x9, #0
        csel x8, x8, xzr, ne
1:      ret
