/*
 * PROJECT:     liberoxs
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     win32k's memcpy, memmove and memset: the kernel's (ntos/ke/arm64/lxcopy.S)
 *
 * win32k has its own from the C library. Those cost a trap for every few bytes of a program's
 * memory that macOS cannot map whole, such as a window's title in a DLL; the kernel's cost one.
 * The imports are RtlCopyMemory, which is memmove, and RtlFillMemory: the C names would clash with
 * these.
 */
    .text
    .align 2
    .global memcpy
    .global memmove
    .global memset
memcpy:
memmove:
    adrp    x16, __imp_RtlCopyMemory
    ldr     x16, [x16, :lo12:__imp_RtlCopyMemory]
    br      x16

/* memset(to, byte, bytes) returns to; RtlFillMemory(to, bytes, byte) returns nothing */
    .def memset
    .scl 2
    .type 32
    .endef
    .seh_proc memset
memset:
    stp     x29, x30, [sp, #-32]!
    .seh_save_fplr_x 32
    mov     x29, sp
    .seh_set_fp
    .seh_endprologue
    str     x0, [sp, #16]
    and     w3, w1, #0xff
    mov     x1, x2
    mov     w2, w3
    adrp    x16, __imp_RtlFillMemory
    ldr     x16, [x16, :lo12:__imp_RtlFillMemory]
    blr     x16
    ldr     x0, [sp, #16]
    .seh_startepilogue
    ldp     x29, x30, [sp], #32
    .seh_save_fplr_x 32
    .seh_endepilogue
    ret
    .seh_endproc
