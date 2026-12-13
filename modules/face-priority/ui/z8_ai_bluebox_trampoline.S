/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1)
 * Native Plane 3 Sky-Blue Focus Box Trampolines:
 *   1. Hook 0x403EE36C (bl 0x40695D94) -> bl z8_fp_plane3_clut_hook
 *      Returns custom 31-entry RGBA8888 CLUT with Vivid Sky-Blue at [11] & [30]
 *      (or stock 0x44B7BCD8 under SAFE.FLAG).
 *   2. Hook 0x40380A9C (b 0x4038171C)  -> b  z8_fp_plane3_box_entry
 *      Non-destructively recolors active primary yellow focus boxes -> Sky-Blue
 *      before calling stock 0x4038171C (LCD/EVF/HDMI dirty-check + HW/SW draw),
 *      then restores caller buffer untouched.
 */
.text
.balign 4

.global z8_fp_plane3_clut_hook
.type   z8_fp_plane3_clut_hook, %function
z8_fp_plane3_clut_hook:
    b       z8_fp_plane3_clut_c
.size   z8_fp_plane3_clut_hook, . - z8_fp_plane3_clut_hook

.global z8_fp_plane3_box_entry
.type   z8_fp_plane3_box_entry, %function
z8_fp_plane3_box_entry:
    b       z8_fp_plane3_box_wrap_c
.size   z8_fp_plane3_box_entry, . - z8_fp_plane3_box_entry
