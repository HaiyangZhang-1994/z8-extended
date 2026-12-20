/* SPDX-License-Identifier: GPL-3.0-only
 * Stage M0.2-A + r133 Mode B ARM64 Trampolines (in pb_fix37, pure scalar, 0 FP/SIMD/LL-SC).
 */
.section .text.pb_c2t_tramp, "ax", %progbits
.align 2

/* Hook #1 (0x40FE7508) & Hook #2 (0x40FE7CBC): BL callsites to DspFramework_SubmitAsync (0x40C909A8).
 * Preserves x0..x7 and x30 across pb_c2t_on_submit(req), then tail-calls 0x40C909A8. */
.global pb_c2t_submit_hook
pb_c2t_submit_hook:
    stp x29, x30, [sp, #-80]!
    stp x0,  x1,  [sp, #16]
    stp x2,  x3,  [sp, #32]
    stp x4,  x5,  [sp, #48]
    stp x6,  x7,  [sp, #64]
    bl  pb_c2t_on_submit
    ldp x6,  x7,  [sp, #64]
    ldp x4,  x5,  [sp, #48]
    ldp x2,  x3,  [sp, #32]
    ldp x0,  x1,  [sp, #16]
    ldp x29, x30, [sp], #80
    b   pb_c2t_orig_submit

/* Hook #3 (0x40FE86F8): entry of Core2_Complete_CB(w0=cb_code, x1=req*).
 * Displaced instruction: mov w8, #0x3 (0x52800068). Resumes at 0x40FE86FC. */
.global pb_c2t_complete_tramp
pb_c2t_complete_tramp:
    stp x29, x30, [sp, #-160]!
    stp x0,  x1,  [sp, #16]
    stp x2,  x3,  [sp, #32]
    stp x4,  x5,  [sp, #48]
    stp x6,  x7,  [sp, #64]
    stp x8,  x9,  [sp, #80]
    stp x10, x11, [sp, #96]
    stp x12, x13, [sp, #112]
    stp x14, x15, [sp, #128]
    stp x16, x17, [sp, #144]
    bl  pb_c2t_on_complete
    ldp x16, x17, [sp, #144]
    ldp x14, x15, [sp, #128]
    ldp x12, x13, [sp, #112]
    ldp x10, x11, [sp, #96]
    ldp x8,  x9,  [sp, #80]
    ldp x6,  x7,  [sp, #64]
    ldp x4,  x5,  [sp, #48]
    ldp x2,  x3,  [sp, #32]
    ldp x0,  x1,  [sp, #16]
    ldp x29, x30, [sp], #160
    mov w8, #0x3
    b   pb_c2t_complete_resume

/* Hook #4 (0x410FA29C): upstream busy-skip return 6 in 0x410FA1F0.
 * Displaced instruction: orr w23, wzr, #6 (0x320007f7). Resumes at 0x410FA2A0. */
.global pb_c2t_busyskip_tramp
pb_c2t_busyskip_tramp:
    stp x8,  x9,  [sp, #-32]!
    stp x10, x11, [sp, #16]
    movz x8, #0xb050
    movk x8, #0x1171, lsl #16
    movk x8, #0x000a, lsl #32
    ldr  w9, [x8]
    cbnz w9, 1f
    movz x8, #0xdc00
    movk x8, #0x1171, lsl #16
    movk x8, #0x000a, lsl #32
    ldr  w9, [x8]
    movz w10, #0x3243
    movk w10, #0x3154, lsl #16
    cmp  w9, w10
    b.ne 1f
    ldr  w9, [x8, #0x14]
    add  w9, w9, #1
    str  w9, [x8, #0x14]
1:
    ldp x10, x11, [sp, #16]
    ldp x8,  x9,  [sp], #32
    orr w23, wzr, #6
    b   pb_c2t_busyskip_resume

/* Hook #5/#6 (0x40FEA228, 0x40FEA288): BL AnimalParser (0x40FE76A8) with x24=veh_ctx, x27=flags, w22=val */
.global pb_m1_ani_parser_hook
pb_m1_ani_parser_hook:
    stp x29, x30, [sp, #-80]!
    bl  pb_m1_orig_ani_parser
    stp x0,  x1,  [sp, #16]
    stp x2,  x3,  [sp, #32]
    stp x4,  x5,  [sp, #48]
    stp x6,  x7,  [sp, #64]
    mov w0, #1
    mov x1, x24
    mov x2, x27
    mov w3, w22
    bl  pb_m1_mirror_sibling
    ldp x6,  x7,  [sp, #64]
    ldp x4,  x5,  [sp, #48]
    ldp x2,  x3,  [sp, #32]
    ldp x0,  x1,  [sp, #16]
    ldp x29, x30, [sp], #80
    ret

/* Hook #7/#8 (0x40FEA210, 0x40FEA278): BL VehicleParser (0x40FE7E68) with x25=ani_ctx, x27=flags, w22=val */
.global pb_m1_veh_parser_hook
pb_m1_veh_parser_hook:
    stp x29, x30, [sp, #-80]!
    bl  pb_m1_orig_veh_parser
    stp x0,  x1,  [sp, #16]
    stp x2,  x3,  [sp, #32]
    stp x4,  x5,  [sp, #48]
    stp x6,  x7,  [sp, #64]
    mov w0, #0
    mov x1, x25
    mov x2, x27
    mov w3, w22
    bl  pb_m1_mirror_sibling
    ldp x6,  x7,  [sp, #64]
    ldp x4,  x5,  [sp, #48]
    ldp x2,  x3,  [sp, #32]
    ldp x0,  x1,  [sp, #16]
    ldp x29, x30, [sp], #80
    ret
