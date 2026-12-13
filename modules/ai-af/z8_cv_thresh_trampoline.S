/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1)
 * ARM CV Consumer Per-Mode Threshold Table & SubjectDb Admission Trampolines.
 *
 * Hook Site C1 (Stage 1 Pre-Filter Threshold Convergence):
 *   ROM VA:   0x40FF033C (orig insn 0x52807D32 = mov w18, #0x3e9)
 *   Patched:  bl z8_cv_thresh_s1_trampoline
 *   Contract:
 *     - Entry: w0  = stock threshold from 0x44005A88 / 0x440070DC / 0x440071CC / [bucket+0x144]
 *              w28 = part_type (0..14), w27 = mode_row (0..4), w19 = has_tracked (0/1)
 *              x16 = &det->sub_cls ([x16] = sub_cls, [x16,#-8] = raw det->score)
 *              x24 = &cv_state_ptr (0x0A03BD4D50), w25 = tracked_cat, x11 = cat_grp
 *              x13 = shifted 0xC38 mask (bit0 = dyn_eye), x8 = det_idx, x12 = boost_idx
 *              [sp_caller + 0x31C] = subj_mode (u32, stored at 0x40FEFFD8; 0 SP mods in fn)
 *     - Preserves x1..x17 and x19..x29 bit-for-bit; returns effective threshold in w0;
 *       replays `mov w18, #0x3e9` and returns to 0x40FF0340 (`cmp x12, x8`).
 *
 * Hook Site C2 (Stage 2 New-Track / SubjectDb Slot Admission):
 *   ROM VA:   0x40FF1194 (orig insn 0x94002D1F = bl 0x40ffc610)
 *   Patched:  bl z8_cv_thresh_s2_trampoline
 *   Contract:
 *     - Entry: x0  = det (x27; [x0,#0x14]=score, [x0,#0x18]=part_type, [x0,#0x1c]=sub_cls)
 *              x8  = ROM threshold entry VA (0x440062D0..0x44006B3F)
 *              w21 = stock Stage-2 threshold
 *              [sp_caller + 0x100] = ctx_arg ([ctx_arg+0xD8] = subj_mode; 0 SP mods in fn)
 *     - Updates w21 with adjusted threshold, restores x0 and x30, tail-branches to 0x40FFC610.
 *
 * Pure ARMv8.0-A Cortex-A53: 0 FP, 0 SIMD, 0 Q-spills, 0 literal pools, 0 LL/SC, 16B stack aligned.
 */

    .section .text.z8_cv_thresh_s1_trampoline, "ax", %progbits
    .align 2
    .global z8_cv_thresh_s1_trampoline
    .type   z8_cv_thresh_s1_trampoline, %function

z8_cv_thresh_s1_trampoline:
    /* Save ALL live caller-saved registers x1..x17 + x29, x30 (20 regs = 160 B, 16B-aligned) */
    sub     sp, sp, #160
    stp     x1,  x2,  [sp, #0]
    stp     x3,  x4,  [sp, #16]
    stp     x5,  x6,  [sp, #32]
    stp     x7,  x8,  [sp, #48]
    stp     x9,  x10, [sp, #64]
    stp     x11, x12, [sp, #80]
    stp     x13, x14, [sp, #96]
    stp     x15, x16, [sp, #112]
    stp     x17, x29, [sp, #128]
    str     x30,      [sp, #144]
    add     x29, sp,  #128

    /* Compute raw score (w5): 1001 if x12 == x8 (stock overlap boost), else [x16, #-8] */
    mov     w5, #0x3e9
    cmp     x12, x8
    b.eq    1f
    ldur    w5, [x16, #-8]
1:
    /* w1 = (part_type & 0xFF) | ((mode_row & 0xFF) << 8) | ((subj_mode & 0xFF) << 16) | ((w13 & 1) << 24)
     * Note: caller SP == sp + 160 (0xA0), so [sp_caller + 0x31C] == [sp + 0x3BC] (0x3BC/4 = 0xEF). */
    and     w1, w28, #0xff
    bfi     w1, w27, #8, #8
    ldr     w6, [sp, #0x3bc]
    bfi     w1, w6,  #16, #8
    bfi     w1, w13, #24, #1

    /* w2 = (has_tracked & 1) | ((cat_grp & 0xFF) << 8) | ((tracked_cat & 0xFF) << 16) */
    and     w2, w19, #1
    bfi     w2, w11, #8, #8
    bfi     w2, w25, #16, #8

    /* x3 = &det->sub_cls (x16); x4 = *(uint64_t *)x24 (cv_state_va) */
    mov     x3, x16
    ldr     x4, [x24]

    /* w0 already holds stock threshold -> returns effective threshold in w0 */
    bl      z8_cv_thresh_eval_s1

    /* Restore x1..x17, x29, x30 (keep returned threshold in w0!) */
    ldr     x30,      [sp, #144]
    ldp     x17, x29, [sp, #128]
    ldp     x15, x16, [sp, #112]
    ldp     x13, x14, [sp, #96]
    ldp     x11, x12, [sp, #80]
    ldp     x9,  x10, [sp, #64]
    ldp     x7,  x8,  [sp, #48]
    ldp     x5,  x6,  [sp, #32]
    ldp     x3,  x4,  [sp, #16]
    ldp     x1,  x2,  [sp, #0]
    add     sp, sp, #160

    /* Replay displaced instruction at 0x40FF033C and return to 0x40FF0340 */
    mov     w18, #0x3e9
    ret

    .size   z8_cv_thresh_s1_trampoline, . - z8_cv_thresh_s1_trampoline


    .section .text.z8_cv_thresh_s2_trampoline, "ax", %progbits
    .align 2
    .global z8_cv_thresh_s2_trampoline
    .type   z8_cv_thresh_s2_trampoline, %function

z8_cv_thresh_s2_trampoline:
    /* Standard BL call site (0x40FF1194: bl 0x40ffc610); save x0 (det) + x29, x30 */
    stp     x29, x30, [sp, #-32]!
    mov     x29, sp
    str     x0, [sp, #16]

    /* z8_cv_thresh_eval_s2(w0=w21 stock_th, x1=x8 rom_entry_va, w2=[det+0x18] part_type,
     *                      x3=det, x4=ctx_arg@[sp_caller+0x100 == sp+0x120]) */
    mov     x3, x0
    ldr     w2, [x0, #0x18]
    mov     w0, w21
    mov     x1, x8
    ldr     x4, [sp, #0x120]
    bl      z8_cv_thresh_eval_s2
    mov     w21, w0

    /* Restore x0 (det), x29, x30 and tail-branch to stock 0x40FFC610 without literal pool */
    ldr     x0, [sp, #16]
    ldp     x29, x30, [sp], #32
    movz    x16, #0xc610
    movk    x16, #0x40ff, lsl #16
    br      x16

    .size   z8_cv_thresh_s2_trampoline, . - z8_cv_thresh_s2_trampoline
