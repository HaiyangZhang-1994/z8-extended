/*
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1) Hook Site A1 Trampoline
 *
 * Hook Site A1:
 *   ROM VA:      0x40FEAEC0 (file offset 0x00E8AEC0 in z8-c311-main.bin)
 *   Original:    0x940034AD  (bl #0x40ff8174  ; CvAlgorithmService::commitSubjectSelection)
 *   Patched:     bl z8_faceprio_a1_trampoline (direct +/-128 MiB BL into .ext_menu, zero veneer)
 *
 * Hard Static Audit Compliance:
 *   - 0 FP instructions, 0 SIMD instructions, 0 Q-register spills
 *   - 0 literal pools in .text (uses movz/movk + br x16 to resume stock 0x40FF8174)
 *   - 0 writable sections, 0 tlbi/at/ttbr/eret, 0 split LL/SC
 *   - AAPCS64 16-byte stack alignment (176 B caller-save frame matching sq_hooks.S)
 */

    .section .text.entry, "ax", @progbits
    .align 2
    .global z8_faceprio_a1_trampoline
    .type   z8_faceprio_a1_trampoline, %function

z8_faceprio_a1_trampoline:
    /* Save caller-saved GP registers (x0..x18) + FP/LR (x29, x30): 22 regs = 176 B */
    sub     sp, sp, #176
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x29, [sp, #144]
    str     x30,      [sp, #160]
    add     x29, sp,  #144

    /* x0 still holds z8_commit_ctx_t *ctx; call FacePrio then Subject Policy P1-P4 */
    bl      sy_save_face
    ldr     x0, [sp, #0]
    bl      z8_faceprio_a1_pre_c
    ldr     x0, [sp, #0]
    bl      z8_subject_policy_on_commit

    /* Restore all caller-saved GP registers + original LR (x30 -> 0x40FEAEC4) */
    ldr     x30,      [sp, #160]
    ldp     x18, x29, [sp, #144]
    ldp     x16, x17, [sp, #128]
    ldp     x14, x15, [sp, #112]
    ldp     x12, x13, [sp, #96]
    ldp     x10, x11, [sp, #80]
    ldp     x8,  x9,  [sp, #64]
    ldp     x6,  x7,  [sp, #48]
    ldp     x4,  x5,  [sp, #32]
    ldp     x2,  x3,  [sp, #16]
    ldp     x0,  x1,  [sp, #0]
    add     sp, sp, #176

    /* Tail-branch to stock 0x40FF8174 (CvAlgorithmService::commitSubjectSelection)
     * without literal pool. x16 is AAPCS64 IP0 scratch and unused by 0x40FF8174. */
    movz    x16, #0x8174
    movk    x16, #0x40ff, lsl #16
    br      x16

    .size   z8_faceprio_a1_trampoline, . - z8_faceprio_a1_trampoline

/*
 * Hook Site A0 (r110 Multi-Person Atomic VIP Command Wrapper):
 *   ROM VA:      0x40FEAE50 (file offset 0x00E8AE50 in z8-c311-main.bin)
 *   Original:    0xD63F0100  (blr x8  ; SubjectSelectService::callbackDispatch(0x04160009, sl))
 *   Patched:     bl z8_faceprio_a0_trampoline
 *   Contract:    x0 = 0x04160009, x1 = 0x0A03BD2F80 (sl), x8 = callback fn ptr, x19 = cv_self
 *                Saves callee-saved x19, x20, x29, x30 (32 B = 16B-aligned) and returns to 0x40FEAE54.
 */
    .align 2
    .global z8_faceprio_a0_trampoline
    .type   z8_faceprio_a0_trampoline, %function

z8_faceprio_a0_trampoline:
    sub     sp, sp, #32
    stp     x19, x20, [sp, #0]
    stp     x29, x30, [sp, #16]
    add     x29, sp,  #16
    mov     x2, x8
    mov     x3, x19
    bl      z8_faceprio_a0_wrap_c
    ldp     x29, x30, [sp, #16]
    ldp     x19, x20, [sp, #0]
    add     sp, sp, #32
    ret

    .size   z8_faceprio_a0_trampoline, . - z8_faceprio_a0_trampoline

/*
 * Hook Site A0b (r123 Post-0x40DAF2C4-Memcpy VIP cmd=6 Injector):
 *   ROM VA:      0x410EDA58 (file offset 0x00F8DA58 in z8-c311-main.bin)
 *   Original:    0x97F3061B  (bl #0x40daf2c4 ; copies 0x1B4 B ctrl block into SS+0x8694..0x8848)
 *   Patched:     bl z8_faceprio_a0_post_sync_trampoline (direct -7.1 MiB BL into .hil_ctrl)
 *   Contract:    x0 = SS_STATE + 0x8694; return value void; preserves x19..x29 per AAPCS64;
 *                0 FP, 0 SIMD, 0 Q-spills, 0 literal pools, 16-byte stack aligned.
 */
    .section .hil_ctrl.r123, "ax", @progbits
    .align 2
    .global z8_faceprio_a0_post_sync_trampoline
    .type   z8_faceprio_a0_post_sync_trampoline, %function

z8_faceprio_a0_post_sync_trampoline:
    sub     sp, sp, #16
    stp     x29, x30, [sp, #0]
    mov     x29, sp

    /* 1. Run stock 0x40DAF2C4(x0 = SS_STATE + 0x8694) first */
    movz    x16, #0xf2c4
    movk    x16, #0x40da, lsl #16
    blr     x16

    /* 2. Re-inject VIP cmd=6 AFTER 0x40DAF2C4 memcpy if armed by Hook A0 wrap */
    bl      z8_faceprio_a0_post_sync_c

    ldp     x29, x30, [sp, #0]
    add     sp, sp, #16
    ret

    .size   z8_faceprio_a0_post_sync_trampoline, . - z8_faceprio_a0_post_sync_trampoline
