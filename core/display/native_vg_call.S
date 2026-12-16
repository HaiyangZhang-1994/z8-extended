/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * AAPCS64 trampoline into Nikon Z8 OpenVG vgCreatePath() from integer-only C.
 * Signature:
 *   VGPath vgCreatePath(VGint pathFormat = 0, VGPathDatatype datatype = 3 (F),
 *                       VGfloat scale = 1.0f, VGfloat bias = 0.0f,
 *                       VGint segHint = 0, VGint coordHint = 0,
 *                       VGbitfield capabilities = 0xfff);
 */
    .text
    .global fx_native_vg_create_path
    .type   fx_native_vg_create_path, %function
fx_native_vg_create_path:
    mov     x16, x0
    mov     w0, #0
    mov     w1, #3
    fmov    s0, #1.0
    fmov    s1, wzr
    mov     w2, #0
    mov     w3, #0
    mov     w4, #0xfff
    br      x16
    .size   fx_native_vg_create_path, . - fx_native_vg_create_path
