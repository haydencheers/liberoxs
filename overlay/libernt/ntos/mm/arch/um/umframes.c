/*
 * PROJECT:     liberoxs
 * FILE:        ntos/mm/arch/um/umframes.c
 * PURPOSE:     Frame choice for user pages: 16 KiB groups in contiguous frames
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * macOS maps memory 16 KiB at a time. The NT kernel in the macOS process sees
 * a program's memory through a mirror at the program's own addresses, so the
 * four 4 KiB pages of an aligned 16 KiB group must sit in four contiguous,
 * aligned frames of guest RAM: page i of the group in frame Base + i.
 *
 * A page whose group already has a page in place goes next to it. The first
 * page of a group looks for an aligned block of four free frames. Either way,
 * if that frame is gone, any frame will do: the group then cannot be mirrored
 * and the host does those accesses the slow way.
 */
#include <mm/include/mienv.h>
#include <mm/include/mm.h>

#define UM_GROUP 4

static ULONG MiUmCursor;
volatile LONG64 MiUmGroupHits, MiUmGroupMisses;

static BOOLEAN
MiUmFrameFree(PMI_PFN_DATABASE Db, ULONG Frame)
{
    UCHAR State = MI_PEEK(Db->Pfn[Frame].State);

    return State == MiPageFree || State == MiPageZeroed;
}

ULONG
MiUmAllocateDemandZeroPage(PMI_PFN_DATABASE Db, ULONG Flags, PMI_ADDRESS_SPACE Space, PMI_PTE Slot,
                           ULONG64 VirtualAddress)
{
    ULONG Index = (ULONG)(VirtualAddress >> PAGE_SHIFT) & (UM_GROUP - 1);
    PMI_PTE First = Slot - Index;	/* a group never crosses a table page */
    ULONG Preferred = MI_FRAME_INVALID, Frame, Other, Scanned, Limit;

    /* system pages, and machines with memory outside the direct map (user pages
       belong there; liberoxs maps all guest RAM directly, so never), as usual */
    if (Space->IsSystem || ((Flags & MI_ALLOCATE_HIGH) && MI_PEEK(Db->Window.SlotCount) != 0))
        return MiPfnAllocatePage(Db, Flags);

    for (Other = 0; Other < UM_GROUP; Other++)
    {
        MI_PTE Pte;

        if (Other == Index)
            continue;
        Pte = MiArchPteRead(&First[Other]);
        if (MiArchPteIsValid(Pte) && !MiArchPteIsBlock(Pte, 0))
        {
            ULONG64 Base = MiArchPteFrame(Pte) - Other;

            if ((Base & (UM_GROUP - 1)) == 0)
                Preferred = (ULONG)Base + Index;
            break;
        }
    }

    if (Preferred == MI_FRAME_INVALID)
    {
        /* the first page of its group: find an aligned block of four free frames */
        Limit = (Db->DirectFrames - Db->FirstFrame) / UM_GROUP;
        for (Scanned = 0; Scanned < Limit && Scanned < 4096; Scanned++)
        {
            ULONG Base = (MiUmCursor & ~(UM_GROUP - 1));

            if (Base < Db->FirstFrame || Base + UM_GROUP > Db->DirectFrames)
                Base = (Db->FirstFrame + UM_GROUP - 1) & ~(UM_GROUP - 1);
            MiUmCursor = Base + UM_GROUP;
            if (MiUmFrameFree(Db, Base) && MiUmFrameFree(Db, Base + 1) && MiUmFrameFree(Db, Base + 2) &&
                MiUmFrameFree(Db, Base + 3))
            {
                Preferred = Base + Index;
                break;
            }
        }
    }

    Frame = (Preferred != MI_FRAME_INVALID) ? MiPfnAllocatePagePreferred(Db, Flags, Preferred)
                                            : MiPfnAllocatePage(Db, Flags);
    if (Frame == Preferred)
        MI_ATOMIC_ADD64(&MiUmGroupHits, 1);
    else
        MI_ATOMIC_ADD64(&MiUmGroupMisses, 1);
    return Frame;
}
