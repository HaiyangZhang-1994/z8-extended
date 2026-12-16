/* SPDX-License-Identifier: GPL-3.0-only
 * Thin Z8 C3.11 / V66 photo hook adapters preserving original ABI and registers.
 */
.text
.align 2
.global z8_np_original_resize
.type z8_np_original_resize,%function
z8_np_original_resize:
    stp x28,x27,[sp,#-0x60]!
    ldr x16,=0x40eaafc4
    br x16
.global z8_np_original_thumbnail
.type z8_np_original_thumbnail,%function
z8_np_original_thumbnail:
    stp x28,x26,[sp,#-0x50]!
    ldr x16,=0x40eab76c
    br x16
.global z8_np_original_cleanup
.type z8_np_original_cleanup,%function
z8_np_original_cleanup:
    str x22,[sp,#-0x30]!
    ldr x16,=0x40ea44d4
    br x16
.global z8_np_original_review_func
.type z8_np_original_review_func,%function
z8_np_original_review_func:
    stp x28,x27,[sp,#-0x60]!
    ldr x16,=0x40eade1c
    br x16

.global z8_np_wait64_stub
.type z8_np_wait64_stub,%function
z8_np_wait64_stub:
    mov x4,x19
    b z8_np_hook_wait64
.global z8_np_wait54_stub
.type z8_np_wait54_stub,%function
z8_np_wait54_stub:
    mov x4,x19
    b z8_np_hook_wait54
.global z8_np_thumbnail_resize_stub
.type z8_np_thumbnail_resize_stub,%function
z8_np_thumbnail_resize_stub:
    mov x1,x21
    b z8_np_hook_thumbnail_resize
.global z8_np_engine19_stub
.type z8_np_engine19_stub,%function
z8_np_engine19_stub:
    mov x2,x19
    mov w3,#0
    b z8_np_hook_engine_ex
.global z8_np_engine19_job2_stub
.type z8_np_engine19_job2_stub,%function
z8_np_engine19_job2_stub:
    mov x2,x19
    mov w3,#1
    b z8_np_hook_engine_ex
.global z8_np_engine21_stub
.type z8_np_engine21_stub,%function
z8_np_engine21_stub:
    mov x2,x21
    mov w3,#0
    b z8_np_hook_engine_ex
.global z8_np_review_scaler1_stub
.type z8_np_review_scaler1_stub,%function
z8_np_review_scaler1_stub:
    ldr x1,[x19,#0x18]
    b z8_np_hook_review_scaler
.global z8_np_review_scaler2_stub
.type z8_np_review_scaler2_stub,%function
z8_np_review_scaler2_stub:
    mov x1,x19
    b z8_np_hook_review_scaler
.global z8_np_hevc19_start_stub
.type z8_np_hevc19_start_stub,%function
z8_np_hevc19_start_stub:
    mov x2,x19
    b z8_np_hook_hevc_start
.global z8_np_hevc19_finish_stub
.type z8_np_hevc19_finish_stub,%function
z8_np_hevc19_finish_stub:
    mov x1,x19
    b z8_np_hook_hevc_finish
.global z8_np_hevc20_sync_stub
.type z8_np_hevc20_sync_stub,%function
z8_np_hevc20_sync_stub:
    mov x1,x20
    b z8_np_hook_hevc_sync
.global z8_np_mn_inject_stub
.type z8_np_mn_inject_stub,%function
z8_np_mn_inject_stub:
    stp x29,x30,[sp,#-16]!
    mov x0,x22
    mov x1,x20
    mov x2,x19
    mov w3,w24
    bl z8_np_hook_mn_inject
    mov w24,w0
    ldp x29,x30,[sp],#16
    and w8,w24,#0xffff
    movz x16,#0x6540
    movk x16,#0x40d2,lsl #16
    br x16
.section .note.GNU-stack,"",%progbits
