/*
 * PROJECT:     liberoxs
 * FILE:        ntos/mm/arch/um/umframes.h
 * PURPOSE:     Frame choice: 16 KiB groups of pages in contiguous frames
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <mm/include/mienv.h>

/* NVS's hooks: a demand-zero fault (fault.c), and a page committed at a known address */
#define MI_ALLOCATE_PAGE_FOR_VA(Db, Flags, Space, Va) MiUmAllocatePageForVa((Db), (Flags), (Space), (Va))
#define MI_ALLOCATE_DEMAND_ZERO_PAGE(Db, Flags, Space, Slot, Va) \
    MiUmAllocateDemandZeroPage((Db), (Flags), (Space), (Slot), (Va))

struct _MI_PFN_DATABASE;
struct _MI_ADDRESS_SPACE;
ULONG MiUmAllocatePageForVa(struct _MI_PFN_DATABASE *Db, ULONG Flags, struct _MI_ADDRESS_SPACE *Space,
                            ULONG64 VirtualAddress);
/* the frame for page Index of a group whose other pages are in Neighbor[] (MI_UM_NO_FRAME: none) */
#define MI_UM_NO_FRAME (~0ULL)
ULONG MiUmAllocateInGroup(struct _MI_PFN_DATABASE *Db, ULONG Flags, ULONG Index, const ULONG64 *Neighbor);
/* four frames for a whole group: the first; MI_FRAME_INVALID when no block could be had */
ULONG MiUmAllocateGroup(struct _MI_PFN_DATABASE *Db, ULONG Flags);
/*
 * Addresses that Windows never uses, near its drivers: the host puts code of
 * its own there (liberoxs host/kfast.c), which a branch from a driver has to
 * reach (128 MB). Start and end of each.
 */
#define MI_UM_ROOMS 4
#define MI_UM_ROOM_BYTES (4ULL << 20)
extern volatile ULONG64 MiUmHostRoom[MI_UM_ROOMS][2];
ULONG MiUmAllocateDemandZeroPage(struct _MI_PFN_DATABASE *Db, ULONG Flags, struct _MI_ADDRESS_SPACE *Space,
                                 PMI_PTE Slot, ULONG64 VirtualAddress);

/* after a fault: the rest of its 16 KiB group, where committed (ntfault.c) */
VOID MiUmFillGroup(struct _MI_ADDRESS_SPACE *Space, ULONG64 VirtualAddress, BOOLEAN UserMode);
