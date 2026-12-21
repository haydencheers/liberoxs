/*
 * PROJECT:     liberoxs
 * FILE:        ntos/mm/arch/um/umframes.h
 * PURPOSE:     Frame choice for user pages: 16 KiB groups in contiguous frames
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <mm/include/mienv.h>

/* NVS's demand-zero hook (fault.c) */
#define MI_ALLOCATE_DEMAND_ZERO_PAGE(Db, Flags, Space, Slot, Va) \
    MiUmAllocateDemandZeroPage((Db), (Flags), (Space), (Slot), (Va))

struct _MI_PFN_DATABASE;
struct _MI_ADDRESS_SPACE;
ULONG MiUmAllocateDemandZeroPage(struct _MI_PFN_DATABASE *Db, ULONG Flags, struct _MI_ADDRESS_SPACE *Space,
                                 PMI_PTE Slot, ULONG64 VirtualAddress);
