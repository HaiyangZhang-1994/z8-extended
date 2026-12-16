/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / r139 C 4.56) IPU Directory Persistence & GDMA Suppression Hooks.
 *
 * Strictly zero FP/SIMD, zero LL-SC/atomics, zero stack traffic, pure scratch regs.
 * Placed in .face_vault.l744 (0x40A14000..0x40A20000, ~2.6 MiB from 0x40C9B2DC).
 *
 * Lock Control Block @ 0x0A11724F60 (Z8AiHubState + 0x360, 32 B):
 *   +0x00 u32 magic         ('L744' = 0x3434374C)
 *   +0x04 u32 active        (1 = locked, 0 = stock)
 *   +0x08 u32 locked_off    (0x00500000)
 *   +0x0C u32 locked_size   (32B-aligned, non-zero, off+size <= 0x00980000)
 *   +0x10 u32 reapply_count
 *   +0x14 u32 gdma_skip_cnt
 *   +0x18 u32 reject_count
 *   +0x1C u16 commit_in_progress (1 = gate all 7 IPU submitters)
 *   +0x1E u16 blocked_submits
 */
    .section .face_vault.l744,"ax",%progbits
    .align 4

/* Hook 1: Patch 0x40c9b2dc (`ret` at tail of ipu_init_dir) -> `b z8_hook_ipu_init_dir_tail`.
 * Callee-saved x19..x25, x30, sp are already restored; uses only x8..x15. */
    .global z8_hook_ipu_init_dir_tail
    .type   z8_hook_ipu_init_dir_tail, %function
z8_hook_ipu_init_dir_tail:
    movz    x8, #0x4f60
    movk    x8, #0x1172, lsl #16
    movk    x8, #0x000a, lsl #32

    ldr     w9, [x8, #0]
    movz    w10, #0x374c
    movk    w10, #0x3434, lsl #16
    cmp     w9, w10
    b.ne    .Ldir_ret

    ldr     w9, [x8, #4]
    cmp     w9, #1
    b.ne    .Ldir_ret

    ldr     w11, [x8, #8]           /* locked_off */
    ldr     w12, [x8, #12]          /* locked_size */

    movz    w10, #0x0050, lsl #16   /* 0x00500000 */
    cmp     w11, w10
    b.ne    .Ldir_reject

    cbz     w12, .Ldir_reject
    tst     w12, #0x1f
    b.ne    .Ldir_reject

    adds    w10, w11, w12           /* end_off = locked_off + locked_size */
    b.cs    .Ldir_reject
    movz    w9, #0x0098, lsl #16    /* MAX_SAFE_END_OFF = 0x00980000 (0x0A0166C000) */
    cmp     w10, w9
    b.hi    .Ldir_reject

    movz    x13, #0x01a0
    movk    x13, #0x02e9, lsl #16
    movk    x13, #0x000a, lsl #32   /* 0x0A02E901A0 = &IPU_DIR */
    ldr     x14, [x13]
    cbz     x14, .Ldir_ret

    orr     x15, x11, x12, lsl #32  /* (locked_size << 32) | locked_off */
    str     x15, [x14, #0xae8]      /* atomic 64-bit write to IPU_DIR[6].{offset,size} */
    dsb     sy

    ldr     w9, [x8, #16]           /* reapply_count++ */
    add     w9, w9, #1
    str     w9, [x8, #16]
    dsb     sy
    ret

.Ldir_reject:
    ldr     w9, [x8, #24]           /* reject_count++ */
    add     w9, w9, #1
    str     w9, [x8, #24]
    dsb     sy
.Ldir_ret:
    ret
    .size z8_hook_ipu_init_dir_tail, .-z8_hook_ipu_init_dir_tail

/* Hook 2: Patch 0x40c9ab8c (`bl 0x40ca9aa0` in ipu_load_models) -> `bl z8_hook_ipu_load_models_gdma`.
 * Preserves x0..x7; uses only x8..x10. Checks x28 (subidx) in {6,7,8}. */
    .global z8_hook_ipu_load_models_gdma
    .type   z8_hook_ipu_load_models_gdma, %function
z8_hook_ipu_load_models_gdma:
    movz    x8, #0x4f60
    movk    x8, #0x1172, lsl #16
    movk    x8, #0x000a, lsl #32

    ldr     w9, [x8, #0]
    movz    w10, #0x374c
    movk    w10, #0x3434, lsl #16
    cmp     w9, w10
    b.ne    .Llm_call_orig

    ldr     w9, [x8, #4]
    cmp     w9, #1
    b.ne    .Llm_call_orig

    sub     x9, x28, #6
    cmp     x9, #2
    b.hi    .Llm_call_orig

    ldr     w9, [x8, #20]           /* gdma_skip_cnt++ */
    add     w9, w9, #1
    str     w9, [x8, #20]
    dsb     sy
    b       ipu_load_models_skip_resume /* 0x40c9ab9c */

.Llm_call_orig:
    b       ipu_load_models_gdma_orig   /* 0x40ca9aa0 (tail call with x30=0x40c9ab90) */
    .size z8_hook_ipu_load_models_gdma, .-z8_hook_ipu_load_models_gdma

/* Hook 3: Patch 0x40c9ac08 (`movz x9, #0x80` entry of ipu_load_one) -> `b z8_hook_ipu_load_one_entry`.
 * Preserves x0, x2..x7; sets w1=1 (native skip_dma) if w0 (slot_idx) in {11,12,13} and L744 active. */
    .global z8_hook_ipu_load_one_entry
    .type   z8_hook_ipu_load_one_entry, %function
z8_hook_ipu_load_one_entry:
    movz    x8, #0x4f60
    movk    x8, #0x1172, lsl #16
    movk    x8, #0x000a, lsl #32

    ldr     w9, [x8, #0]
    movz    w10, #0x374c
    movk    w10, #0x3434, lsl #16
    cmp     w9, w10
    b.ne    .Llo_resume

    ldr     w9, [x8, #4]
    cmp     w9, #1
    b.ne    .Llo_resume

    sub     w9, w0, #11
    cmp     w9, #2
    b.hi    .Llo_resume

    mov     w1, #1                  /* native skip_dma = 1 */
    ldr     w9, [x8, #20]           /* gdma_skip_cnt++ */
    add     w9, w9, #1
    str     w9, [x8, #20]
    dsb     sy

.Llo_resume:
    movz    x9, #0x80               /* displaced stock insn @ 0x40c9ac08 */
    b       ipu_load_one_resume     /* 0x40c9ac0c */
    .size z8_hook_ipu_load_one_entry, .-z8_hook_ipu_load_one_entry

/* Hook 4 (r141): Patch 0x40c9a05c (`mov x8, #0xd8ec` entry of ipu_is_ready) -> `b z8_hook_ipu_is_ready`.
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
