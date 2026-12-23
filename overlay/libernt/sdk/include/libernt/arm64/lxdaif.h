/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     What each processor has of its own: the interrupt mask (DAIF),
 *              the PCR, and the few registers the host cannot leave to the CPU
 *
 * Under liberoxs a Windows processor is a thread of the macOS process, and the
 * kernel runs at EL0. x18 is cleared by macOS and TPIDR_EL1 traps, so a
 * processor's own data hangs on the thread: TPIDRRO_EL0 is where macOS keeps the
 * thread's pthread_getspecific values, and the host has taken two of them, one for
 * the PCR and one for the host's block (host/kcpu.h).
 *
 * The danger is being interrupted, and moved to another processor, between
 * finding the block and using it. So each use is one of these pieces, whole:
 *     mrs x, tpidrro_el0; and x, x, #-8; ldr x, [x, #slot]; one load or store at x
 *     mrs x, tpidrro_el0; and x, x, #-8; ldr x, [x, #slot]; ldr y; change y; str y
 * and the host, before it takes an interrupt inside one, goes back to its start
 * (host/kirq.c, restart). Nothing in one may be lost by doing it again.
 *
 * DAIF: every access would trap to the host, which emulates it. The host keeps it
 * in the block, so these read and write that directly. An interrupt the host could
 * not deliver because IRQs were masked sets LX_CPU_WAITING; unmasking then uses the
 * real instruction, whose trap lets the host deliver it.
 *
 * The kernel's internal arm64 ke.h makes _disable, _enable, ARM64_DAIFSET and
 * ARM64_DAIFCLR these too, for all of the kernel (measured before: the idle
 * loop and KeIsExecutingDpc alone trapped about 1.7 million times a minute).
 * Elsewhere these are the instructions themselves.
 */

#pragma once

#ifndef __ASSEMBLER__
#include <libernt/arm64/sysreg.h>
#endif

#if defined(LIBEROXS)

/* keep these in step with host/kcpu.h */
#define LX_SLOT_CPU     3200    /* pthread key 400 */
#define LX_SLOT_PCR     3208    /* 401 */
#define LX_CPU_DAIF     0x4000
#define LX_CPU_WAITING  0x4008  /* an interrupt waits for the kernel to unmask */
#define LX_CPU_TPIDR    0x4010  /* the user thread's TPIDR_EL0 (ctxswitch.S) */
#define LX_CPU_MASK     0x4018  /* the interrupt controller's mask, an IRQL (liberoxs.c) */
#define LX_STR2(x) #x
#define LX_STR(x) LX_STR2(x)

#ifdef __ASSEMBLER__

/* the host's block in \reg */
/*
 * The current thread. Not with mrs tpidr_el1 and a load: between the two the thread
 * may go on on another processor, and would find another thread there. These four
 * instructions are started again when an interrupt comes among them (host/kirq.c).
 */
.macro LX_THREAD reg
    mrs     \reg, tpidrro_el0
    and     \reg, \reg, #-8
    ldr     \reg, [\reg, #LX_SLOT_PCR]
    ldr     \reg, [\reg, #PcCurrentThread]
.endm

.macro LX_CPU reg
    mrs     \reg, tpidrro_el0
    and     \reg, \reg, #-8
    ldr     \reg, [\reg, #LX_SLOT_CPU]
.endm

#else

#define LX_FIND(slot) "mrs %0, tpidrro_el0\n\tand %0, %0, #-8\n\tldr %0, [%0, #" LX_STR(slot) "]\n\t"

#define LX_READ(slot, offset) \
    __extension__ ({ \
        unsigned __int64 _lx_v; \
        __asm__ __volatile__(LX_FIND(slot) "ldr %0, [%0, #" LX_STR(offset) "]" : "=r"(_lx_v) :: "memory"); \
        _lx_v; \
    })
#define LX_WRITE(slot, offset, value) \
    do \
    { \
        unsigned __int64 _lx_b; \
        __asm__ __volatile__(LX_FIND(slot) "str %1, [%0, #" LX_STR(offset) "]" \
                             : "=&r"(_lx_b) : "r"((unsigned __int64)(value)) : "memory"); \
    } while (0)

#define LX_DAIF_IRQ 0x80ULL
#define LxReadDaif() LX_READ(LX_SLOT_CPU, LX_CPU_DAIF)
#define LxIrqWaiting() LX_READ(LX_SLOT_CPU, LX_CPU_WAITING)

FORCEINLINE
void
LxWriteDaif(_In_ unsigned __int64 Daif)
{
    if (!(Daif & LX_DAIF_IRQ) && LxIrqWaiting())
        ARM64_WRITE_SYSREG(DAIF, Daif);
    else
        LX_WRITE(LX_SLOT_CPU, LX_CPU_DAIF, Daif & 0x3C0);
}

#define LX_DAIF_CHANGE(op, Imm) \
    do \
    { \
        unsigned __int64 _lx_b, _lx_d; \
        __asm__ __volatile__(LX_FIND(LX_SLOT_CPU) \
                             "ldr %1, [%0, #" LX_STR(LX_CPU_DAIF) "]\n\t" \
                             op " %1, %1, %2\n\t" \
                             "str %1, [%0, #" LX_STR(LX_CPU_DAIF) "]" \
                             : "=&r"(_lx_b), "=&r"(_lx_d) : "r"((unsigned __int64)(Imm) << 6) : "memory"); \
    } while (0)

/* DAIFSet #Imm: masking needs no trap */
#define LxDaifSet(Imm) LX_DAIF_CHANGE("orr", Imm)

/* DAIFClr #Imm: unmasking traps only when an interrupt waits for it (the host
 * also looks again every half millisecond while one waits) */
#define LxDaifClr(Imm) \
    do \
    { \
        if (((Imm) & 2) && LxIrqWaiting()) \
            __asm__ __volatile__("msr daifclr, #" #Imm ::: "memory"); \
        else \
            LX_DAIF_CHANGE("bic", Imm); \
    } while (0)

/* this processor's PCR from now on */
#define LxSetPcr(Pcr) \
    do \
    { \
        unsigned __int64 _lx_b; \
        __asm__ __volatile__("mrs %0, tpidrro_el0\n\tand %0, %0, #-8\n\tstr %1, [%0, #" LX_STR(LX_SLOT_PCR) "]" \
                             : "=&r"(_lx_b) : "r"(Pcr) : "memory"); \
    } while (0)

#endif /* __ASSEMBLER__ */

#elif !defined(__ASSEMBLER__)

#define LxReadDaif() ARM64_READ_SYSREG(DAIF)
#define LxWriteDaif(Daif) ARM64_WRITE_SYSREG(DAIF, (Daif))
#define LxDaifSet(Imm) ARM64_DAIFSET(Imm)
#define LxDaifClr(Imm) ARM64_DAIFCLR(Imm)

#endif

