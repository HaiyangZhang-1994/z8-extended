/* Preserve all integer registers and condition flags at non-call entry hooks.
 * C helpers compile -mgeneral-regs-only, so SIMD/FP state is untouched. */
.text
.macro save_all
 sub sp,sp,#256
 stp x0,x1,[sp,#0]
 stp x2,x3,[sp,#16]
 stp x4,x5,[sp,#32]
 stp x6,x7,[sp,#48]
 stp x8,x9,[sp,#64]
 stp x10,x11,[sp,#80]
 stp x12,x13,[sp,#96]
 stp x14,x15,[sp,#112]
 stp x16,x17,[sp,#128]
 stp x18,x19,[sp,#144]
 stp x20,x21,[sp,#160]
 stp x22,x23,[sp,#176]
 stp x24,x25,[sp,#192]
 stp x26,x27,[sp,#208]
 stp x28,x29,[sp,#224]
 mrs x9,nzcv
 stp x30,x9,[sp,#240]
.endm
.macro restore_all
 ldp x30,x9,[sp,#240]
 msr nzcv,x9
 ldp x28,x29,[sp,#224]
 ldp x26,x27,[sp,#208]
 ldp x24,x25,[sp,#192]
 ldp x22,x23,[sp,#176]
 ldp x20,x21,[sp,#160]
 ldp x18,x19,[sp,#144]
 ldp x16,x17,[sp,#128]
 ldp x14,x15,[sp,#112]
 ldp x12,x13,[sp,#96]
 ldp x10,x11,[sp,#80]
 ldp x8,x9,[sp,#64]
 ldp x6,x7,[sp,#48]
 ldp x4,x5,[sp,#32]
 ldp x2,x3,[sp,#16]
 ldp x0,x1,[sp,#0]
 add sp,sp,#256
.endm
.global live_irq_entry
live_irq_entry:
 save_all
 bl live_irq_notify
 restore_all
 stp x19,x30,[sp,#-16]!
 b live_irq_resume
.global live_press_entry
live_press_entry:
 save_all
 bl live_press_notify
 restore_all
 b live_old_movie_press
.macro epoch_entry name, resume
.global \name
\name:
 save_all
 bl live_epoch_notify
 restore_all
 ldr w8,[x0,#4]
 b \resume
.endm
epoch_entry live_start_entry, live_start_resume
epoch_entry live_stop_entry, live_stop_resume
epoch_entry live_hold_entry, live_hold_resume
.global live_pool_wrap
live_pool_wrap:
 save_all
 bl live_pool_notify
 restore_all
 b live_old_pool
.global live_closed_entry
live_closed_entry:
 strh wzr,[x29,x28]
 save_all
 mov x0,x21
 bl live_closed_notify
 restore_all
 b live_closed_resume
.global live_w5_bringup_entry
live_w5_bringup_entry:
 save_all
 bl live_w5_bringup_notify
 restore_all
 sub sp,sp,#0x80
 b live_w5_bringup_resume
/* v69 HangFix Layer 2B: ProRes HW bring-up entry at 0x40cb0f34 (ProRes REC & PB).
 * 0x40cb0f34 takes 0 args and immediately calls 0x40c001f4 (standard AAPCS64),
 * so only x30 needs preservation around live_prores_bringup_notify (which preserves x19..x29). */
.global live_prores_bringup_entry
live_prores_bringup_entry:
 stp x29,x30,[sp,#-16]!
 bl live_prores_bringup_notify
 ldp x29,x30,[sp],#16
 stp x21,x20,[sp,#-0x20]!
 movz x16,#0x0f38
 movk x16,#0x40cb,lsl #16
 br x16
/* v39: shutter-sound gate. BL replaces the stock `ldrb w8,[x8]` at 0x40f9cb64
 * (x8 = 0xa03bc7008, the stock mute byte; cbnz w8 follows and takes the stock
 * silent path). x30 already holds the return 0x40f9cb68; the stock function
 * saved its own x30 in the prologue. Returns w8 = stock byte, or 1 to mute. */
.global live_shutter_entry
live_shutter_entry:
 save_all
 ldrb w0,[x8]
 bl live_shutter_gate
 str x0,[sp,#64]
 restore_all
 ret

/* v52 passive wrappers at original BL sites, preserving original arguments,
 * every integer register and NZCV before tail-calling the original function. */
.section .live_extra,"ax"
.global live_shutter_prepare_entry
live_shutter_prepare_entry:
 save_all
 ldrb w1,[x0,#8]
 mov w0,#1
 bl live_shutter_diag
 restore_all
 b live_shutter_prepare
.global live_shutter_fire_entry
live_shutter_fire_entry:
 save_all
 mov w1,w0
 mov w0,#2
 bl live_shutter_diag
 restore_all
 b live_stock_shutter_fire

/* Zero-Fenestra direct stock trampolines (replacing Fenestra 0x401cd3ec & 0x401cd788).
 *   0x4032e130 stock insn: mov x9, #0xac48  -> resumes at 0x4032e134
 *   0x40d60ec8 stock insn: stp x25, x24, [sp, #-0x40]! -> resumes at 0x40d60ecc (pb_system_entry) */
.global live_old_menu_text
live_old_menu_text:
 mov x9,#0xac48
 b live_menu_text_resume
.global live_old_system_dispatch
live_old_system_dispatch:
 stp x25,x24,[sp,#-0x40]!
 b live_system_dispatch_resume
