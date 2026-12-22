/*
 * PROJECT:     liberoxs
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     The kernel's memcpy, memmove and memset, for a host that helps
 *
 * Memory macOS cannot map (four 4 KiB pages not side by side in RAM) costs a
 * trap for each access. In these routines the registers say at every load and
 * store what is left to do, so at the first trap the host does all of it
 * (host/kstart.c, copy_for_kernel):
 *   LxCopyForward..LxCopyBackward   x3 to, x1 from, x2 bytes left
 *   LxCopyBackward..LxFill          the same, x3 and x1 one past the end
 *   LxFill..LxFillEnd               x3 to, x4 the byte eight times, x2 bytes left
 * Cursors move only after the stores. No FP/SIMD, no stack.
 */
    .text
    .align 4
    .global memcpy
    .global memmove
    .global memset
    .global LxCopyForward
    .global LxCopyBackward
    .global LxFill
    .global LxFillEnd

memcpy:
memmove:
    mov     x3, x0
    sub     x4, x0, x1
    cmp     x4, x2
    b.lo    .Lbackward              // to is inside [from, from + bytes)

LxCopyForward:
1:  cmp     x2, #64
    b.lo    2f
    ldp     x4, x5, [x1]
    ldp     x6, x7, [x1, #16]
    ldp     x8, x9, [x1, #32]
    ldp     x10, x11, [x1, #48]
    stp     x4, x5, [x3]
    stp     x6, x7, [x3, #16]
    stp     x8, x9, [x3, #32]
    stp     x10, x11, [x3, #48]
    add     x1, x1, #64
    add     x3, x3, #64
    sub     x2, x2, #64
    b       1b
2:  cmp     x2, #8
    b.lo    3f
    ldr     x4, [x1]
    str     x4, [x3]
    add     x1, x1, #8
    add     x3, x3, #8
    sub     x2, x2, #8
    b       2b
3:  cbz     x2, 4f
    ldrb    w4, [x1]
    strb    w4, [x3]
    add     x1, x1, #1
    add     x3, x3, #1
    sub     x2, x2, #1
    b       3b
4:  ret

.Lbackward:
    add     x1, x1, x2
    add     x3, x3, x2
LxCopyBackward:
1:  cmp     x2, #64
    b.lo    2f
    ldp     x4, x5, [x1, #-16]
    ldp     x6, x7, [x1, #-32]
    ldp     x8, x9, [x1, #-48]
    ldp     x10, x11, [x1, #-64]
    stp     x4, x5, [x3, #-16]
    stp     x6, x7, [x3, #-32]
    stp     x8, x9, [x3, #-48]
    stp     x10, x11, [x3, #-64]
    sub     x1, x1, #64
    sub     x3, x3, #64
    sub     x2, x2, #64
    b       1b
2:  cmp     x2, #8
    b.lo    3f
    ldr     x4, [x1, #-8]
    str     x4, [x3, #-8]
    sub     x1, x1, #8
    sub     x3, x3, #8
    sub     x2, x2, #8
    b       2b
3:  cbz     x2, 4f
    ldrb    w4, [x1, #-1]
    strb    w4, [x3, #-1]
    sub     x1, x1, #1
    sub     x3, x3, #1
    sub     x2, x2, #1
    b       3b
4:  ret

memset:
    mov     x3, x0
    and     x4, x1, #0xff
    orr     x4, x4, x4, lsl #8
    orr     x4, x4, x4, lsl #16
    orr     x4, x4, x4, lsl #32
LxFill:
1:  cmp     x2, #64
    b.lo    2f
    stp     x4, x4, [x3]
    stp     x4, x4, [x3, #16]
    stp     x4, x4, [x3, #32]
    stp     x4, x4, [x3, #48]
    add     x3, x3, #64
    sub     x2, x2, #64
    b       1b
2:  cmp     x2, #8
    b.lo    3f
    str     x4, [x3]
    add     x3, x3, #8
    sub     x2, x2, #8
    b       2b
3:  cbz     x2, 4f
    strb    w4, [x3]
    add     x3, x3, #1
    sub     x2, x2, #1
    b       3b
4:  ret
LxFillEnd:
    ret
