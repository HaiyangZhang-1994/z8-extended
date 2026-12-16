/* SPDX-License-Identifier: GPL-3.0-only
 * Standalone aspect_fix for pure z8-extended builds (without external NFP).
 * Forces 3:2 mode (w2=1) for 1024x682 / 1280x852 frames, executes the
 * displaced stock instruction at 0x407138D0, and resumes at 0x407138D4.
 */
.text
.global live_native_aspect_fix
live_native_aspect_fix:
    cbnz w2, done
    cmp w0, #1024
    b.ne check1280
    cmp w1, #682
    b.eq live32
    b done
check1280:
    cmp w0, #1280
    b.ne done
    cmp w1, #852
    b.ne done
live32:
    mov w2, #1
done:
    stp x23, x22, [sp, #-0x30]!
    ldr x16, =0x407138d4
    br x16
