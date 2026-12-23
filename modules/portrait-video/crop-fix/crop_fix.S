/* SPDX-License-Identifier: GPL-3.0-only */
/* Replace only the default 8K initial crop for Live Photo sizes (1024x682, 1280x852, 1280x720).
 * 40cf7d08 has w9=stock width, w8=stock height, x0=decoder config, x19=crop state.
 * The native scaler still computes all coefficients and output dimensions.
 * No MMIO access, no clamp at the low-level scaler, no changed resource plan.
 */
.text
.global live_native_crop_fix
live_native_crop_fix:
    stp  x10, x11, [sp, #-16]!
    mov  w10, #7680
    cmp  w9, w10
    mov  w10, #4320
    ccmp w8, w10, #0, eq
    b.ne done
    ldr  w10, [x0, #8]
    cbnz w10, done
    ldr  w10, [x0, #4]
    cmp  w10, #1
    b.hi done
    movz x10, #0x0904
    movk x10, #0x045f, lsl #16
    movk x10, #0x000a, lsl #32
    ldrh w11, [x10, #2]
    ldrh w10, [x10]
    cmp  w10, #1280
    b.ne 1f
    cmp  w11, #852
    b.eq 2f
    cmp  w11, #720
    b.eq 2f
    b    done
1:  cmp  w10, #1024
    b.ne done
    cmp  w11, #682
    b.ne done
2:  mov  w9, w10
    mov  w8, w11
done:
    ldp  x10, x11, [sp], #16
    strh w9, [x19, #0x14]
    b    fw_crop_resume
