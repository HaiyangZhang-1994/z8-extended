/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.09 Pure-EL1 Slow & Quick Motion (S&Q) AArch64 ROM Hook Trampolines.
 *
 * Linked strictly inside .ext_menu (0x401B0000..0x401E2000).
 * ZERO FP/SIMD instructions, ZERO Q-spills, ZERO Split LL/SC, ZERO writable globals.
 *
 * Stock-Exact Hook Sites (disjoint from all Stage 0/1/2/3 hooks;
 * Hooks 10 & 11 cleanly chain directly to Stage 0 C64 BMP hooks 0x40B69150 / 0x40B691B0):
 *    1. 0x40D09094 (29bf40b9: ldr w9, [x25, #0xbc])      -> sq_muxer_fps_entry      (Pipeline A H.264/H.265)
 *    2. 0x402F72F8 (f37b48a9: ldp x19, x30, [sp, #0x80]) -> sq_vui_fps_entry        (Wave5 VPS + SPS VUI)
 *    3. 0x407269BC (5f050071: cmp w10, #0x1)             -> sq_audio_mute_entry     (Pipeline A audio mute)
 *    4. 0x40D08514 (79040034: cbz w25, 0x40d085a0)       -> sq_isp_gate_entry       (Pipeline A ISP decimation)
 *    5. 0x402F66F4 (3d0740f9: ldr x29, [x25, #0x8])      -> sq_w5_tail_pad_entry    (Wave5 4-frame tail-pad)
 *    6. 0x41020F80 (ab220029: stp w11, w8, [x21])        -> sq_key_hook_entry
 *    7. 0x404D8CD4 (09250839: strb w9, [x8, #521])       -> sq_imenu_enable_entry
 *    8. 0x404CC4C8 (55d94029: ldp w21, w22, [x10,#4])    -> sq_imenu_tile0_entry
 *    9. 0x404D3128 (150940b9: ldr w21, [x8, #8])         -> sq_imenu_banner_entry
 *   10. 0x4032DC80 (34ed2014: b 0x40b69150)              -> sq_bmp_desc_entry       (0x8100..0x810D)
 *   11. 0x4032DD60 (14ed2014: b 0x40b691b0)              -> sq_bmp_ptr_entry        (0x8100..0x810D)
 *   12. 0x4038D510 (f75bbda9: stp x23,x22,[sp,#-0x30]!)  -> sq_rec_orient_lock_entry
 *   13. 0x40D212A4 (a20640f9: ldr x2, [x21, #0x8])       -> sq_muxer_b_fps_entry    (Pipeline B ProRes/N-RAW)
 *   14. 0x40727C0C (083140b9: ldr w8, [x8, #0x30])       -> sq_audio_mute_b_entry   (Pipeline B audio mute)
 *   15. 0x40D201DC (bd080034: cbz w29, 0x40d202f0)       -> sq_isp_gate_b_entry     (Pipeline B ISP decimation)
 *   16.  0x406D2900 (28a41029: stp w8, w9, [x1, #0x84])   -> sq_nctg_fps_entry       (NCTG Tag 0x0016 FPS)
 *   16b. 0x406D29D4 (28a41129: stp w8, w9, [x1, #0x8c])   -> sq_nctg_cap_fps_entry   (NCTG Tag 0x0017 FPS match)
 *   17.  0x4053C728 (e103162a: mov w1, w22)               -> sq_g2_focus_text_entry  (g2 Page 0x1F6 focus label)
 *   18.  0x40523ED8 (61620091: add x1, x19, #24)          -> sq_g1_banner_text_entry (g1 Page 0x1F4 focus banner)
 *   19.  0x4071AFF0 (03641794: bl #0x40cf3ffc)            -> sq_pb_cfg_fix_entry     (MoviePlayCfg slow-mo sanitizer)
 *   20.  0x40D51974 (7a9b0994: bl #0x40fb875c)            -> z8_enroll_s2_hook_entry (Full-shutter S2 enroll capture)
 *   21.  0x405352FC (e103162a: mov w1, w22)               -> fp_f2_focus_text_entry  (Photo f2 Page 0x1D1 focus label)
 *   22.  0x40CF9A04 (88020039: strb w8, [x20])            -> sq_pb_group_fix_entry   (Playback reorder group fix)
 *   23.  0x4048B2BC (ffc300d1: sub sp, sp, #0x30)         -> sq_imenu_activate_entry (Video i-menu touch/OK S&Q switch)
 *   24.  0x402F3EB8 (0a791f53: lsl w10, w8, #1)           -> sq_pb_ring_entry       (AVC playback bitstream allocation)
 */
    .section .text.sq_hooks, "ax", %progbits
    .align 2

.macro SQ_SAVE_CALLER
    sub sp, sp, #176
    stp x0,  x1,  [sp, #0]
    stp x2,  x3,  [sp, #16]
    stp x4,  x5,  [sp, #32]
    stp x6,  x7,  [sp, #48]
    stp x8,  x9,  [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x29, [sp, #144]
    str x30,      [sp, #160]
.endm

.macro SQ_RESTORE_CALLER
    ldr x30,      [sp, #160]
    ldp x18, x29, [sp, #144]
    ldp x16, x17, [sp, #128]
    ldp x14, x15, [sp, #112]
    ldp x12, x13, [sp, #96]
    ldp x10, x11, [sp, #80]
    ldp x8,  x9,  [sp, #64]
    ldp x6,  x7,  [sp, #48]
    ldp x4,  x5,  [sp, #32]
    ldp x2,  x3,  [sp, #16]
    ldp x0,  x1,  [sp, #0]
    add sp, sp, #176
.endm

/* ============================================================================
 * Hook 1: 0x40D09094 (ldr w9, [x25, #0xbc]) — Muxer Open FPS & Session Init
 * ============================================================================ */
    .global sq_muxer_fps_entry
    .type sq_muxer_fps_entry, %function
sq_muxer_fps_entry:
    SQ_SAVE_CALLER
    mov x0, x21
    mov x1, x20
    mov x2, x25
    bl  sq_on_muxer_open
    SQ_RESTORE_CALLER
    ldr w9, [x25, #0xbc]
    b   sq_muxer_fps_resume

/* ============================================================================
 * Hook 2: 0x402F72F8 (ldp x19, x30, [sp, #0x80]) — Wave5 VPS + SPS VUI Override
 *   Runs at epilogue of 0x402f6c10 after BOTH VPS (+0xB0/+0xB4) and SPS VUI
 *   (+0x1F0/+0x1F4) have been written; x19 (w5_param) & x20 (enc_row) are live.
 * ============================================================================ */
    .global sq_vui_fps_entry
    .type sq_vui_fps_entry, %function
sq_vui_fps_entry:
    SQ_SAVE_CALLER
    mov x0, x19
    mov x1, x20
    bl  sq_on_vui_setup
    SQ_RESTORE_CALLER
    ldp x19, x30, [sp, #0x80]
    b   sq_vui_fps_resume

/* ============================================================================
 * Hook 3: 0x407269BC (cmp w10, #0x1) — Master Audio Format Auto-Mute
 * ============================================================================ */
    .global sq_audio_mute_entry
    .type sq_audio_mute_entry, %function
sq_audio_mute_entry:
    SQ_SAVE_CALLER
    mov w0, w9
    bl  sq_on_audio_mute
    str x0, [sp, #72]        /* replace saved x9 leaving x8 intact */
    SQ_RESTORE_CALLER
    cmp w10, #0x1
    b   sq_audio_mute_resume

/* ============================================================================
 * Hook 4: 0x40D08514 (cbz w25, 0x40d085a0) — ISP->Wave5 Frame Decimation Gate
 * ============================================================================ */
    .global sq_isp_gate_entry
    .type sq_isp_gate_entry, %function
sq_isp_gate_entry:
    cbz w25, .Lsq_isp_drop
    SQ_SAVE_CALLER
    bl  sq_on_isp_frame
    cmp w0, #0
    SQ_RESTORE_CALLER
    b.eq .Lsq_isp_drop
    b   sq_isp_keep_resume
.Lsq_isp_drop:
    b   sq_isp_drop_resume

/* ============================================================================
 * Hook 5: 0x402F66F4 (ldr x29, [x25, #0x8]) — Wave5 4-Frame Batch Flush Tail-Pad
 * ============================================================================ */
    .global sq_w5_tail_pad_entry
    .type sq_w5_tail_pad_entry, %function
sq_w5_tail_pad_entry:
    SQ_SAVE_CALLER
    bl  sq_on_w5_tail_pad
    cmp w0, #0
    SQ_RESTORE_CALLER
    b.ne .Lsq_w5_clean_pad
    ldr x29, [x25, #8]
    b   sq_w5_err_resume
.Lsq_w5_clean_pad:
    ldr x29, [x25, #8]
    ldr x19, [x25, #0x18]
    b   sq_w5_pad_resume

/* ============================================================================
 * Hook 6: 0x41020F80 (stp w11, w8, [x21]) — Hotkey + Fn+Dial + Video i-Menu Input
 * ============================================================================ */
    .global sq_key_hook_entry
    .type sq_key_hook_entry, %function
sq_key_hook_entry:
    stp w11, w8, [x21]
    SQ_SAVE_CALLER
    mov x0, x20
    mov x1, x21
    bl  sq_on_key_decode
    SQ_RESTORE_CALLER
    b   sq_key_hook_resume

/* ============================================================================
 * Hook 7: 0x404D8CD4 (strb w9, [x8, #521]) — Video i-Menu Slot 10 Enable
 *   x22 = 0xA032F82A4 ([x22] = mode_id: 165 / 0xA5 = Video i-menu)
 *   w21 = slot_idx (0..11)
 *   w9  = disabled flag (0 = enabled, 1 = greyed out)
 * ============================================================================ */
    .global sq_imenu_enable_entry
    .type sq_imenu_enable_entry, %function
sq_imenu_enable_entry:
    SQ_SAVE_CALLER
    mov w0, w9
    ldr w1, [x22]
    mov w2, w21
    bl  sq_imenu_override_disable
    str x0, [sp, #72]        /* replace saved x9 */
    SQ_RESTORE_CALLER
    strb w9, [x8, #521]
    b   sq_imenu_enable_resume

/* ============================================================================
 * Hook 8: 0x404CC4C8 (ldp w21, w22, [x10, #4]) — Video i-Menu Slot 10 Icon
 *   On entry: w21 = slot_idx (0..11), x10 = matched 24B descriptor entry.
 *   If Video i-menu Slot 10 is active: w21 = 1 (PNG kind), w22 = 0x8100 + mode.
 *   Otherwise chains to sq_imenu_tile0_chain (defaults to sq_imenu_tile0_default;
 *   chained to NFP v0.5.2 marks_i_cell when compat/nfp is active).
 * ============================================================================ */
    .global sq_imenu_tile0_entry
    .type sq_imenu_tile0_entry, %function
sq_imenu_tile0_entry:
    SQ_SAVE_CALLER
    mov w0, w21
    bl  sq_imenu_override_tile_bmp
    cbz w0, .Lsq_tile0_stock
    mov w22, w0
    mov w21, #1
    SQ_RESTORE_CALLER
    b   sq_imenu_tile0_resume
.Lsq_tile0_stock:
    SQ_RESTORE_CALLER
    b   sq_imenu_tile0_chain

    .global sq_imenu_tile0_default
    .type sq_imenu_tile0_default, %function
sq_imenu_tile0_default:
    ldp w21, w22, [x10, #4]
    b   sq_imenu_tile0_resume

/* ============================================================================
 * Hook 9: 0x404D3128 (ldr w21, [x8, #8]) — Video i-Menu Slot 10 Banner Title
 *   On entry: x8 = matched 24B entry, x19 = banner text widget.
 *   Replaces w21 with 0x1F60 + mode when Video i-menu Slot 10 is focused.
 *   Otherwise restores caller regs (incl. x8) and chains to sq_imenu_banner_chain
 *   (defaults to sq_imenu_banner_resume 0x404D312C; chained to NFP v0.5.2
 *   marks_i_refresh when compat/nfp is active).
 * ============================================================================ */
    .global sq_imenu_banner_entry
    .type sq_imenu_banner_entry, %function
sq_imenu_banner_entry:
    ldr w21, [x8, #8]
    SQ_SAVE_CALLER
    mov w0, w21
    mov x1, x19
    bl  sq_imenu_override_banner_text
    cmp w0, w21
    b.eq .Lsq_banner_stock
    mov w21, w0
    SQ_RESTORE_CALLER
    b   sq_imenu_banner_resume
.Lsq_banner_stock:
    SQ_RESTORE_CALLER
    b   sq_imenu_banner_chain

/* ============================================================================
 * Hook 10: 0x4032DC80 (b 0x40B69150) — BMP Descriptor Provider Chain (0x8100..0x810D)
 *   Matches C64 hook_c64_bmp_desc (0x40B69150) ABI verbatim:
 *     w8 = bmp_id, x1 = output struct ([+0]=u16 type 0x0100, [+4]=u32 size, [+16]=u64 ptr)
 *     Non-matching IDs tail-branch directly into C64 (0x40B69150)!
 * ============================================================================ */
    .global sq_bmp_desc_entry
    .type sq_bmp_desc_entry, %function
sq_bmp_desc_entry:
    mov w10, #0x8100
    sub w11, w8, w10
    cmp w11, #14
    b.hs .Lsq_bmp_desc_chain
    stp x19, x30, [sp, #-32]!
    mov x19, x1
    mov w0, w8
    add x1, sp, #16
    bl  sq_bmp_lookup
    mov w8, #0x0100
    ldr w9, [sp, #16]
    strh w8, [x19]
    str  w9, [x19, #4]
    str  x0, [x19, #16]
    ldp x19, x30, [sp], #32
    ret
.Lsq_bmp_desc_chain:
    b   sq_c64_bmp_desc_chain

/* ============================================================================
 * Hook 11: 0x4032DD60 (b 0x40B691B0) — BMP Pointer Provider Chain (0x8100..0x810D)
 *   Matches C64 hook_c64_bmp_ptr (0x40B691B0) ABI verbatim:
 *     w0 = bmp_id, x1 = uint32_t *size_out, x2 = const uint8_t **ptr_out
 *     Non-matching IDs tail-branch directly into C64 (0x40B691B0)!
 * ============================================================================ */
    .global sq_bmp_ptr_entry
    .type sq_bmp_ptr_entry, %function
sq_bmp_ptr_entry:
    mov w11, #0x8100
    sub w12, w0, w11
    cmp w12, #14
    b.hs .Lsq_bmp_ptr_chain
    stp x19, x20, [sp, #-32]!
    str x30, [sp, #16]
    mov x19, x1
    mov x20, x2
    bl  sq_bmp_lookup
    str x0, [x20]
    ldr x30, [sp, #16]
    ldp x19, x20, [sp], #32
    ret
.Lsq_bmp_ptr_chain:
    b   sq_c64_bmp_ptr_chain

/* ============================================================================
 * Hook 12: 0x4038D510 (stp x23, x22, [sp, #-0x30]!) — ● REC Screen UI Orientation Lock
 *   When [0xA031B6038] != 0 in Movie Mode, freezes [0xA03228244] and returns w0 = 0
 *   ("UI orientation unchanged") so viewfinder HUD never flips mid-recording!
 * ============================================================================ */
    .global sq_rec_orient_lock_entry
    .type sq_rec_orient_lock_entry, %function
sq_rec_orient_lock_entry:
    SQ_SAVE_CALLER
    bl  sq_on_ui_pose_update_block
    cmp w0, #0
    SQ_RESTORE_CALLER
    b.ne .Lsq_rec_orient_blocked
    stp x23, x22, [sp, #-0x30]!
    b   sq_rec_orient_lock_resume
.Lsq_rec_orient_blocked:
    mov w0, #0
    ret

/* ============================================================================
 * Hook 13: 0x40D212A4 (ldr x2, [x21, #0x8]) — Pipeline B (ProRes / N-RAW) Muxer Open
 *   x21 = mux_param_b (0xA031C3D40: [+0x10]=W, [+0x14]=H, [+0x18]=den, [+0x1C]=num)
 *   x20 = mov_cfg_b   (0xA031C13C8: [+0x6C]=codec_b: 0=ProRes422HQ, 1=ProResRAW, 2=N-RAW)
 * ============================================================================ */
    .global sq_muxer_b_fps_entry
    .type sq_muxer_b_fps_entry, %function
sq_muxer_b_fps_entry:
    SQ_SAVE_CALLER
    mov x0, x21
    mov x1, x20
    bl  sq_on_muxer_open_b
    SQ_RESTORE_CALLER
    ldr x2, [x21, #0x8]
    b   sq_muxer_b_fps_resume

/* ============================================================================
 * Hook 14: 0x40727C0C (ldr w8, [x8, #0x30]) — Pipeline B (ProRes / N-RAW) Audio Auto-Mute
 *   Caller sp+0x78 holds clamped audio_fmt (0=OFF, 1=AAC, 2=LPCM) just stored by 0x40727C08.
 *   After SQ_SAVE_CALLER (sp -= 176), caller sp+0x78 is at [sp + 176 + 0x78] = [sp + 0x128].
 * ============================================================================ */
    .global sq_audio_mute_b_entry
    .type sq_audio_mute_b_entry, %function
sq_audio_mute_b_entry:
    SQ_SAVE_CALLER
    add x0, sp, #0x128
    bl  sq_on_audio_mute_ptr
    SQ_RESTORE_CALLER
    ldr w8, [x8, #0x30]
    b   sq_audio_mute_b_resume

/* ============================================================================
 * Hook 15: 0x40D201DC (cbz w29, 0x40d202f0) — Pipeline B (ProRes / N-RAW) ISP Frame Gate
 *   Exact All-I mirror of Hook 4 (0x40D08514); uses independent st->isp_seen_b counter.
 * ============================================================================ */
    .global sq_isp_gate_b_entry
    .type sq_isp_gate_b_entry, %function
sq_isp_gate_b_entry:
    cbz w29, .Lsq_isp_b_drop
    SQ_SAVE_CALLER
    bl  sq_on_isp_frame_b
    cmp w0, #0
    SQ_RESTORE_CALLER
    b.eq .Lsq_isp_b_drop
    b   sq_isp_b_keep_resume
.Lsq_isp_b_drop:
    b   sq_isp_b_drop_resume

/* ============================================================================
 * Hook 16: 0x406D2900 (stp w8, w9, [x1, #0x84]) — Nikon NCTG Tag 0x0016 Playback FPS
 *   Writes stock (w8=num, w9=den) to [x1+0x84], then overrides with (out_num, out_den)
 *   when S&Q SLOW mode is active (matching Nikon factory slow-motion Tag 0x0016).
 * ============================================================================ */
    .global sq_nctg_fps_entry
    .type sq_nctg_fps_entry, %function
sq_nctg_fps_entry:
    stp w8, w9, [x1, #0x84]
    SQ_SAVE_CALLER
    add x0, x1, #0x84
    bl  sq_on_nctg_fps
    SQ_RESTORE_CALLER
    b   sq_nctg_fps_resume

/* ============================================================================
 * Hook 17: 0x4053C728 (mov w1, w22) — g2 Custom Controls (Page 0x1F6) Focus Label
 *   On entry: x0 = x25 (text widget), w20 = focused btn_row_idx (0..25), w22 = orig text_id.
 *   Replaces saved x1 with sq_g2_override_focus_text(w22, w20) before bl 0x403f645c.
 * ============================================================================ */
    .global sq_g2_focus_text_entry
    .type sq_g2_focus_text_entry, %function
sq_g2_focus_text_entry:
    SQ_SAVE_CALLER
    mov w0, w22
    mov w1, w20
    bl  sq_g2_override_focus_text
    str x0, [sp, #8]         /* replace saved x1 (leaving x0=x25 & w22 intact) */
    SQ_RESTORE_CALLER
    b   sq_g2_focus_text_resume

/* ============================================================================
 * Hook 18: 0x40523ED8 (add x1, x19, #24) — g1 Custom i-Menu (Page 0x1F4) Focus Banner
 *   On entry: x19 = page ptr ([x19+2]==0x1F4 for Video g1, 0x1CF for Photo f1), w20 = text_id.
 *   Replaces w20 with sq_g1_override_banner_text(w20, x19), then executes add x1, x19, #24.
 * ============================================================================ */
    .global sq_g1_banner_text_entry
    .type sq_g1_banner_text_entry, %function
sq_g1_banner_text_entry:
    SQ_SAVE_CALLER
    mov w0, w20
    mov x1, x19
    bl  sq_g1_override_banner_text
    mov w20, w0
    SQ_RESTORE_CALLER
    add x1, x19, #24
    b   sq_g1_banner_text_resume

/* ============================================================================
 * Hook 16b: 0x406D29D4 (stp w8, w9, [x1, #0x8c]) — Nikon NCTG Tag 0x0017 Capture FPS
 *   Keeps Tag 0x0017 == Tag 0x0016 (out_num/out_den) in S&Q Slow mode so Nikon's
 *   NCTG scanner (0x406CECD8) does not tag 4K/8K/H.265/ProRes/N-RAW clips as
 *   legacy 1080p-only slow-motion (also ensures playback on stock Z8/Z9 bodies).
 * ============================================================================ */
    .global sq_nctg_cap_fps_entry
    .type sq_nctg_cap_fps_entry, %function
sq_nctg_cap_fps_entry:
    stp w8, w9, [x1, #0x8c]
    SQ_SAVE_CALLER
    add x0, x1, #0x8c
    bl  sq_on_nctg_fps
    SQ_RESTORE_CALLER
    b   sq_nctg_cap_fps_resume

/* ============================================================================
 * Hook 19: 0x4071AFF0 (bl #0x40cf3ffc) — MoviePlayCfg Slow-Mo Playback Sanitizer
 *   Standard AAPCS64 BL call: x0 = MoviePlayCfg* (0xA045FA4A0).
 *   Fixes playback of already-recorded r103 S&Q clips & protects all codecs.
 * ============================================================================ */
    .global sq_pb_cfg_fix_entry
    .type sq_pb_cfg_fix_entry, %function
sq_pb_cfg_fix_entry:
    stp x0, x30, [sp, #-16]!
    bl  sq_on_pb_cfg_fix
    ldp x0, x30, [sp], #16
    b   sq_pb_set_cfg_stock

/* ============================================================================
 * Hook 20: 0x40D51974 (bl #0x40fb875c) — Full-Shutter (S2) Enrollment Capture
 *   Standard AAPCS64 BL call: w0 = full_down (1=press, 0=release).
 *   When face enrollment is active (or S2 was latched), triggers enrollment snap
 *   and suppresses real photo release while keeping S1 half-press AF 100% stock!
 * ============================================================================ */
    .global z8_enroll_s2_hook_entry
    .type   z8_enroll_s2_hook_entry, %function
z8_enroll_s2_hook_entry:
    stp x0, x30, [sp, #-16]!
    bl  z8_enroll_s2_intercept_c
    cbnz w0, .Ls2_swallowed
    ldp x0, x30, [sp], #16
    b   z8_enroll_s2_full_req_stock
.Ls2_swallowed:
    ldp x0, x30, [sp], #16
    ret

/* ============================================================================
 * Hook 21: 0x405352FC (mov w1, w22) — Photo f2 Custom Controls (Page 0x1D1) Focus Label
 *   On entry: x0 = x26 (bottom focus-label widget 0x0A81), w20 = focused btn_row_idx (0..24),
 *             w22 = orig text_id. Replaces saved x1 with fp_f2_override_focus_text(w22, w20)
 *             before bl 0x403f645c (ROM_SET_RES).
 * ============================================================================ */
    .global fp_f2_focus_text_entry
    .type   fp_f2_focus_text_entry, %function
fp_f2_focus_text_entry:
    SQ_SAVE_CALLER
    mov w0, w22
    mov w1, w20
    bl  fp_f2_override_focus_text
    str x0, [sp, #8]         /* replace saved x1 (leaving x0=x26 & w22 intact) */
    SQ_RESTORE_CALLER
    b   fp_f2_focus_text_resume
    .size fp_f2_focus_text_entry, . - fp_f2_focus_text_entry

/* ============================================================================
 * Hook 22: 0x40CF9A04 (strb w8, [x20]) — Playback Reorder Group Fix
 *   At tail of 0x40CF9960 (void get_group_gop(u8 *group_out, u8 *gop_out)):
 *   x20 = group_out, x19 = gop_out, w9 = stock_gop (live), w8 & 0xFF = stock_group
 *   (note: 0x40CF99F8 shifts 0x04030101 >> 16 leaving upper byte 0x04 in w8!).
 *   Saves caller-saved w9 & x30, resolves effective group via sq_on_pb_group_fix(),
 *   stores byte to [x20], and resumes at 0x40CF9A08 (strb w9, [x19]).
 * ============================================================================ */
    .global sq_pb_group_fix_entry
    .type   sq_pb_group_fix_entry, %function
sq_pb_group_fix_entry:
    stp x9, x30, [sp, #-16]!
    and w0, w8, #0xff
    bl  sq_on_pb_group_fix
    mov w8, w0
    ldp x9, x30, [sp], #16
    strb w8, [x20]
    b   sq_pb_group_fix_resume
    .size sq_pb_group_fix_entry, . - sq_pb_group_fix_entry

/* ============================================================================
 * Hook 23: 0x4048B2BC (sub sp, sp, #0x30) — Video i-Menu Touch / OK Activate
 *   Invoked via 0x4048BE0C(state=0, ev=0x1c) from rear touchscreen tap-release
 *   (0x4048BAA4 -> 0x4048BDAC) and GUI/virtual OK on Video i-Menu (Pages 0x5D8
 *   landscape & 0x61F portrait). Standard AAPCS64 int fn(void) entry.
 *   When the focused Video i-Menu slot is bound to S&Q via g1 (and Page 0x5D8/
 *   0x61F is on top), sq_imenu_on_activate() cycles S&Q mode (+1) when idle
 *   (or swallows as a safe no-op during active recording), clears touch press
 *   highlight lock-free (0x404CC284), schedules async repaint via imenu_redraw_req,
 *   and returns 1 so we return w0=0 directly (preventing stock 0x4048A6C8(0xE0)
 *   from wiping i-menu state and freezing the camera).
 * ============================================================================ */
    .global sq_imenu_activate_entry
    .type   sq_imenu_activate_entry, %function
sq_imenu_activate_entry:
    stp x29, x30, [sp, #-16]!
    bl  sq_imenu_on_activate
    cbnz w0, .Lsq_imenu_act_handled
    ldp x29, x30, [sp], #16
    sub sp, sp, #0x30
    b   sq_imenu_activate_resume
.Lsq_imenu_act_handled:
    ldp x29, x30, [sp], #16
    mov w0, #0
    ret
    .size sq_imenu_activate_entry, . - sq_imenu_activate_entry

/* Hook 24 in the playback allocator, after the stock Wave5 size query.
 * w0 = query status, w9 = size class, w11 = display pool count.
 * Resume before cmp w9,#0. Stock code publishes w10 to both the allocation
 * request and the decoder. Never change just the decoder's ring limit. */
    .global sq_pb_ring_entry
    .type   sq_pb_ring_entry, %function
sq_pb_ring_entry:
    lsl w10, w8, #1
    cbnz w0, .Lsq_ring_done
    stp x0, x30, [sp, #-32]!
    stp x9, x11, [sp, #16]
    mov x0, x20
    mov w1, w10
    bl  sq_pb_ring_bytes
    mov w10, w0
    ldp x9, x11, [sp, #16]
    ldp x0, x30, [sp], #32
.Lsq_ring_done:
    b   sq_pb_ring_resume
    .size sq_pb_ring_entry, . - sq_pb_ring_entry
