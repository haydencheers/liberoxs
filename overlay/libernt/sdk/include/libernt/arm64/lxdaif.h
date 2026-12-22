/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     The interrupt mask (DAIF) for the busiest places that save,
 *              set and restore it
 *
 * Under liberoxs the kernel runs at EL0, where every DAIF access traps to the
 * host, which emulates it. The host keeps DAIF in KiLiberoxsDaif, so these
 * read and write that directly. An interrupt the host could not deliver
 * because IRQs were masked sets KiLiberoxsIrqWaiting; unmasking then uses the
 * real instruction, whose trap lets the host deliver it.
 * Elsewhere these are the instructions themselves.
 */

#pragma once

#include <libernt/arm64/sysreg.h>

#if defined(LIBEROXS)

#if defined(_MSC_VER)
#define LX_BARRIER() _ReadWriteBarrier()
#else
#define LX_BARRIER() __asm__ __volatile__("" ::: "memory")
#endif

extern volatile unsigned __int64 KiLiberoxsDaif;
extern volatile long KiLiberoxsIrqWaiting;

#define LX_DAIF_IRQ 0x80ULL

FORCEINLINE
unsigned __int64
LxReadDaif(void)
{
    LX_BARRIER();
    return KiLiberoxsDaif;
}

FORCEINLINE
void
LxWriteDaif(_In_ unsigned __int64 Daif)
{
    LX_BARRIER();
    if (!(Daif & LX_DAIF_IRQ) && KiLiberoxsIrqWaiting)
        ARM64_WRITE_SYSREG(DAIF, Daif);
    else
        KiLiberoxsDaif = Daif & 0x3C0;
    LX_BARRIER();
}

/* DAIFSet #Imm: masking needs no trap */
#define LxDaifSet(Imm) do { LX_BARRIER(); KiLiberoxsDaif |= ((unsigned __int64)(Imm) << 6); LX_BARRIER(); } while (0)

#else

#define LxReadDaif() ARM64_READ_SYSREG(DAIF)
#define LxWriteDaif(Daif) ARM64_WRITE_SYSREG(DAIF, (Daif))
#define LxDaifSet(Imm) ARM64_DAIFSET(Imm)

#endif
