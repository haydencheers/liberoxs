/*
 * PROJECT:     liberoxs
 * FILE:        ntos/mm/arch/um/umframes.c
 * PURPOSE:     Frame choice: 16 KiB groups of pages in contiguous frames
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * macOS maps memory 16 KiB at a time. The NT kernel in the macOS process sees
 * its own mappings, and a program's memory, through mirrors at the same
 * addresses, so the four 4 KiB pages of an aligned 16 KiB group must sit in
 * four contiguous, aligned frames of guest RAM: page i of the group in frame
 * Base + i.
 *
 * A page whose group already has a page in place goes next to it. The first
 * page of a group looks for an aligned block of four free frames. Either way,
 * if that frame is gone, any frame will do: the group then cannot be mirrored
 * and the host does those accesses the slow way.
 */
#include <mm/include/mienv.h>
#include <mm/include/mm.h>

#define UM_GROUP 4

static volatile ULONG MiUmCursor;
static volatile LONG MiUmRest;  /* groups to go before the next search for free blocks: there were none */
volatile LONG64 MiUmGroupHits, MiUmGroupMisses;

static BOOLEAN
MiUmFrameFree(PMI_PFN_DATABASE Db, ULONG Frame)
{
    UCHAR State = MI_PEEK(Db->Pfn[Frame].State);

    return State == MiPageFree || State == MiPageZeroed;
}

static BOOLEAN
MiUmFrameUsable(PMI_PFN_DATABASE Db, ULONG Frame)
{
    return MiUmFrameFree(Db, Frame) || MI_PEEK(Db->Pfn[Frame].State) == MiPageStandby;
}

static BOOLEAN
MiUmBlockUsable(PMI_PFN_DATABASE Db, ULONG Base)
{
    return Base >= Db->FirstFrame && Base + UM_GROUP <= Db->DirectFrames && MiUmFrameUsable(Db, Base) &&
           MiUmFrameUsable(Db, Base + 1) && MiUmFrameUsable(Db, Base + 2) && MiUmFrameUsable(Db, Base + 3);
}

/* an aligned block of four free frames (or standby ones), from the cursor on: the frame for page Index of it */
static ULONG
MiUmFindBlock(PMI_PFN_DATABASE Db, ULONG Index, ULONG Most, BOOLEAN Standby)
{
    ULONG Limit = (Db->DirectFrames - Db->FirstFrame) / UM_GROUP, Scanned = 0;

    if (Limit > Most)
        Limit = Most;
    while (Scanned < Limit)
    {
        ULONG Cursor = MI_PEEK(MiUmCursor), Base = Cursor & ~(UM_GROUP - 1);
        BOOLEAN Found = FALSE;

        while (!Found && Scanned++ < Limit)
        {
            if (Base < Db->FirstFrame || Base + UM_GROUP > Db->DirectFrames)
                Base = (Db->FirstFrame + UM_GROUP - 1) & ~(UM_GROUP - 1);
            Found = Standby ? MiUmBlockUsable(Db, Base) :
                    MiUmFrameFree(Db, Base) && MiUmFrameFree(Db, Base + 1) && MiUmFrameFree(Db, Base + 2) &&
                    MiUmFrameFree(Db, Base + 3);
            Base += UM_GROUP;
        }
        /* each block is given to one processor: two that took the same one would scatter each other's group */
        if ((ULONG)InterlockedCompareExchange((volatile LONG *)&MiUmCursor, (LONG)Base, (LONG)Cursor) != Cursor)
            continue;
        if (Found)
            return Base - UM_GROUP + Index;
    }
    return MI_FRAME_INVALID;
}

volatile ULONG64 MiUmHostRoom[MI_UM_ROOMS][2];

/*
 * The same when most memory is in use, by the cache of files say: the lists
 * tell where the few free frames are, and which cached pages would be taken
 * back next. The block around one of the first of a list will do if its other
 * frames can be had too. They came in together, so mostly they can.
 */
static ULONG
MiUmFindListedBlock(PMI_PFN_DATABASE Db, ULONG Index)
{
    static const UCHAR States[] = {MiPageFree, MiPageZeroed, MiPageStandby};
    static volatile LONG Turn;
    ULONG Start = (ULONG)InterlockedIncrement(&Turn), Attempt;

    for (Attempt = 0; Attempt < RTL_NUMBER_OF(States) * MI_PFN_SHARDS; Attempt++)
    {
        PMI_PFN_SHARD Shard = &Db->Shard[(Start + Attempt) & (MI_PFN_SHARDS - 1)];
        PMI_PFN_LIST List = &Shard->List[States[Attempt / MI_PFN_SHARDS]];
        ULONG Frame, Steps, Found = MI_FRAME_INVALID;
        KIRQL OldIrql;

        if (MI_ATOMIC_READ64(&List->Count) == 0)
            continue;

        MI_SPIN_ACQUIRE(&Shard->Lock, &OldIrql);
        Frame = List->Head;
        for (Steps = 0; Steps < 16 && Frame != MI_FRAME_INVALID; Steps++)
        {
            if (MiUmBlockUsable(Db, Frame & ~(UM_GROUP - 1)))
            {
                Found = (Frame & ~(UM_GROUP - 1)) + Index;
                break;
            }
            Frame = Db->Pfn[Frame].Flink;
        }
        MI_SPIN_RELEASE(&Shard->Lock, OldIrql);
        if (Found != MI_FRAME_INVALID)
            return Found;
    }
    return MI_FRAME_INVALID;
}

ULONG
MiUmAllocateInGroup(PMI_PFN_DATABASE Db, ULONG Flags, ULONG Index, const ULONG64 *Neighbor)
{
    ULONG Preferred = MI_FRAME_INVALID, Frame, Other;

    for (Other = 0; Other < UM_GROUP; Other++)
    {
        ULONG64 Base;

        if (Other == Index || Neighbor[Other] == MI_UM_NO_FRAME)
            continue;
        Base = Neighbor[Other] - Other;
        if ((Base & (UM_GROUP - 1)) == 0)
        {
            Preferred = (ULONG)Base + Index;
            break;
        }
        /* a neighbor out of place (taken when no block was found): another may be in place */
    }

    if (Preferred == MI_FRAME_INVALID)
    {
        if (MI_PEEK(MiUmRest) > 0)
            InterlockedDecrement(&MiUmRest);
        else
            Preferred = MiUmFindBlock(Db, Index, 4096, FALSE);
        if (Preferred == MI_FRAME_INVALID && !(Flags & MI_ALLOCATE_NO_RECLAIM))
        {
            Preferred = MiUmFindListedBlock(Db, Index);
            if (Preferred != MI_FRAME_INVALID && MI_PEEK(MiUmRest) <= 0)
                MiUmRest = 256;
        }
    }

    Frame = (Preferred != MI_FRAME_INVALID) ? MiPfnAllocatePagePreferred(Db, Flags, Preferred)
                                            : MiPfnAllocatePage(Db, Flags);

    if (Preferred == MI_FRAME_INVALID && Frame != MI_FRAME_INVALID && Frame >= Db->FirstFrame + 256)
    {
        /*
         * No aligned free block where the search looked: early in start-up the
         * low frames are all in use, and the free ones are where the ordinary
         * allocator works, counting down. Search again a little below the frame
         * it gave, past the few its per-processor cache holds, and give that
         * frame back if a block is found.
         */
        MiUmCursor = (Frame - 256) & ~(UM_GROUP - 1);
        Preferred = MiUmFindBlock(Db, Index, 4096, FALSE);
        if (Preferred != MI_FRAME_INVALID)
        {
            Other = MiPfnAllocatePagePreferred(Db, Flags, Preferred);
            if (Other == Preferred)
            {
                MiPfnShareDecrement(Db, Frame, TRUE);
                Frame = Other;
            }
            else if (Other != MI_FRAME_INVALID)
            {
                MiPfnShareDecrement(Db, Other, TRUE);
            }
        }
    }

    if (Frame == Preferred)
        MI_ATOMIC_ADD64(&MiUmGroupHits, 1);
    else
        MI_ATOMIC_ADD64(&MiUmGroupMisses, 1);
    return Frame;
}

/*
 * All four at once. Page by page, another processor or the ordinary allocator
 * may take the next frame of the block in between; with memory full it takes
 * from the same end of the standby lists, and 3 in 100 pages ended up apart.
 */
ULONG
MiUmAllocateGroup(PMI_PFN_DATABASE Db, ULONG Flags)
{
    ULONG Attempt;

    for (Attempt = 0; Attempt < 8; Attempt++)
    {
        /* at last in all of memory: worth a millisecond for a stack */
        ULONG Base = (Attempt == 0) ? MiUmFindBlock(Db, 0, 4096, FALSE) : (Attempt < 6) ? MiUmFindListedBlock(Db, 0) :
                     MiUmFindBlock(Db, 0, MAXULONG, TRUE);
        ULONG Claimed;

        if (Base == MI_FRAME_INVALID)
            continue;
        for (Claimed = 0; Claimed < UM_GROUP; Claimed++)
        {
            ULONG Frame = MiPfnAllocatePagePreferred(Db, Flags, Base + Claimed);

            if (Frame == Base + Claimed)
                continue;
            if (Frame != MI_FRAME_INVALID)
                MiPfnShareDecrement(Db, Frame, TRUE);
            break;
        }
        if (Claimed == UM_GROUP)
        {
            MI_ATOMIC_ADD64(&MiUmGroupHits, UM_GROUP);
            return Base;
        }
        while (Claimed != 0)
            MiPfnShareDecrement(Db, Base + --Claimed, TRUE);
    }
    return MI_FRAME_INVALID;
}

ULONG
MiUmAllocatePageForVa(PMI_PFN_DATABASE Db, ULONG Flags, PMI_ADDRESS_SPACE Space, ULONG64 VirtualAddress)
{
    ULONG Index = (ULONG)(VirtualAddress >> PAGE_SHIFT) & (UM_GROUP - 1);
    ULONG64 Neighbor[UM_GROUP];
    PMI_PTE First;
    ULONG Other;

    /* machines with memory outside the direct map (liberoxs maps all guest RAM directly, so never), as usual */
    if ((Flags & MI_ALLOCATE_HIGH) && MI_PEEK(Db->Window.SlotCount) != 0)
        return MiPfnAllocatePage(Db, Flags);

    /* a group never crosses a table page; no table yet means no page of the group yet */
    First = MiPtLookup(Space, VirtualAddress & ~((ULONG64)UM_GROUP * PAGE_SIZE - 1), NULL);

    for (Other = 0; Other < UM_GROUP; Other++)
    {
        MI_PTE Pte;

        Neighbor[Other] = MI_UM_NO_FRAME;
        if (Other == Index || First == NULL)
            continue;
        Pte = MiArchPteRead(&First[Other]);
        if (MiArchPteIsValid(Pte) && !MiArchPteIsBlock(Pte, 0))
            Neighbor[Other] = MiArchPteFrame(Pte);
    }
    return MiUmAllocateInGroup(Db, Flags, Index, Neighbor);
}

ULONG
MiUmAllocateDemandZeroPage(PMI_PFN_DATABASE Db, ULONG Flags, PMI_ADDRESS_SPACE Space, PMI_PTE Slot,
                           ULONG64 VirtualAddress)
{
    UNREFERENCED_PARAMETER(Slot);
    return MiUmAllocatePageForVa(Db, Flags, Space, VirtualAddress);
}

/*
 * After a fault: the other pages of the 16 KiB group, through the ordinary
 * fault path as reads that leave guard pages alone (MiFaultForCopy). macOS
 * mirrors memory in 16 KiB pages, so the host can map a group into the
 * kernel's view only when all four of its pages are there; until then every
 * access to the group is done by the host one at a time (measured: tens of
 * thousands per key typed in Notepad, on win32k's per-DC data in user memory,
 * which is committed a 4 KiB page at a time). A committed page comes in as a
 * touch would bring it, next to its group (MiUmAllocateDemandZeroPage); one
 * that is not committed fails here as it would for any access, and stays out.
 */
NTSTATUS MiFaultForCopy(PMI_ADDRESS_SPACE Space, ULONG64 VirtualAddress, BOOLEAN UserMode, BOOLEAN WriteAccess);

VOID
MiUmFillGroup(PMI_ADDRESS_SPACE Space, ULONG64 VirtualAddress, BOOLEAN UserMode)
{
    ULONG64 Group = VirtualAddress & ~(ULONG64)(4 * PAGE_SIZE - 1), Va;

    /* Bringing a neighbour in counts as using it, which ends what MEM_RESET marked on it. A program that
     * marks pages gets only the pages it touches (read without the lock: a count, and either answer is safe) */
    if (UserMode && Space->ResetRoot.NodeCount != 0)
        return;

    for (Va = Group; Va < Group + 4 * PAGE_SIZE; Va += PAGE_SIZE)
    {
        if (Va != (VirtualAddress & ~(ULONG64)(PAGE_SIZE - 1)))
            (VOID)MiFaultForCopy(Space, Va, UserMode, FALSE);
    }
}
