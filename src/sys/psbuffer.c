/**
 * @file sys/psbuffer.c
 *
 * @copyright 2015-2026 Bill Zissimopoulos
 */
/*
 * This file is part of WinFsp.
 *
 * You can redistribute it and/or modify it under the terms of the GNU
 * General Public License version 3 as published by the Free Software
 * Foundation.
 *
 * Licensees holding a valid commercial license may use this software
 * in accordance with the commercial license agreement provided in
 * conjunction with the software.  The terms and conditions of any such
 * commercial license agreement shall govern, supersede, and render
 * ineffective any application of the GPLv3 license to this software,
 * notwithstanding of any reference thereto in the software or
 * associated repository.
 */

#include <sys/driver.h>

#define SafeGetCurrentProcessId()       (PsGetProcessId(PsGetCurrentProcess()))

/* [长期有效] 最低 64 槽 (4 MiB 懒分配 VA/进程)，消除 mt4 QD=32/64 批处理 64K 读触发 alloc_no_reuse VAD/TLB 抖动 */
#define FspProcessBufferCountMax        \
    (8 >= FspProcessorCount ? 64L : (16 <= FspProcessorCount ? 128L : (LONG)(FspProcessorCount * 8U)))
#define ProcessBufferBucketCount        61  /* are you going to have that many file systems? */

typedef struct _FSP_PROCESS_BUFFER_ITEM
{
    DECLSPEC_ALIGN(16) SLIST_HEADER FreeList;
    KSPIN_LOCK SListLock;
    PVOID RawSelf;
    struct _FSP_PROCESS_BUFFER_ITEM *DictNext;
    HANDLE ProcessId;
    volatile LONG RefCount;
    volatile LONG Collected;
    volatile LONG BufferCount;
} FSP_PROCESS_BUFFER_ITEM;

typedef struct _FSP_PROCESS_BUFFER_LIST_ENTRY
{
    DECLSPEC_ALIGN(16) SLIST_ENTRY SListEntry;
    PVOID RawSelf;
    FSP_PROCESS_BUFFER_ITEM *Item;
    PVOID Buffer;
} FSP_PROCESS_BUFFER_LIST_ENTRY;

typedef struct _FSP_PROCESS_BUFFER_BUCKET
{
    KSPIN_LOCK Lock;
    FSP_PROCESS_BUFFER_ITEM *Head;
} FSP_PROCESS_BUFFER_BUCKET;

static FSP_PROCESS_BUFFER_BUCKET ProcessBufferBuckets[ProcessBufferBucketCount];

static VOID FspProcessBufferNotifyRoutine(HANDLE ParentId, HANDLE ProcessId, BOOLEAN Create);

static inline FSP_PROCESS_BUFFER_ITEM *FspProcessBufferAllocItem(HANDLE ProcessId)
{
    PVOID Raw = FspAllocNonPaged(sizeof(FSP_PROCESS_BUFFER_ITEM) + 16);
    if (0 == Raw)
        return 0;

    FSP_PROCESS_BUFFER_ITEM *Item =
        (FSP_PROCESS_BUFFER_ITEM *)(((UINT_PTR)Raw + 15) & ~(UINT_PTR)15);
    RtlZeroMemory(Item, sizeof(*Item));
    ExInitializeSListHead(&Item->FreeList);
    KeInitializeSpinLock(&Item->SListLock);
    Item->RawSelf = Raw;
    Item->ProcessId = ProcessId;
    Item->RefCount = 2; /* 1 for hash bucket, 1 for creating caller */
    return Item;
}

static inline FSP_PROCESS_BUFFER_LIST_ENTRY *FspProcessBufferAllocEntry(
    FSP_PROCESS_BUFFER_ITEM *Item)
{
    PVOID Raw = FspAllocNonPaged(sizeof(FSP_PROCESS_BUFFER_LIST_ENTRY) + 16);
    if (0 == Raw)
        return 0;

    FSP_PROCESS_BUFFER_LIST_ENTRY *Entry =
        (FSP_PROCESS_BUFFER_LIST_ENTRY *)(((UINT_PTR)Raw + 15) & ~(UINT_PTR)15);
    RtlZeroMemory(Entry, sizeof(*Entry));
    Entry->RawSelf = Raw;
    Entry->Item = Item;
    return Entry;
}

static inline VOID FspProcessBufferItemDereference(FSP_PROCESS_BUFFER_ITEM *Item)
{
    if (0 == InterlockedDecrement(&Item->RefCount))
    {
        PSLIST_ENTRY Head = ExInterlockedFlushSList(&Item->FreeList);
        while (0 != Head)
        {
            FSP_PROCESS_BUFFER_LIST_ENTRY *Entry =
                CONTAINING_RECORD(Head, FSP_PROCESS_BUFFER_LIST_ENTRY, SListEntry);
            Head = Head->Next;
            FspFree(Entry->RawSelf);
        }
        FspFree(Item->RawSelf);
    }
}

static inline FSP_PROCESS_BUFFER_ITEM *FspProcessBufferLookupItemLocked(
    FSP_PROCESS_BUFFER_BUCKET *Bucket, HANDLE ProcessId)
{
    for (FSP_PROCESS_BUFFER_ITEM *ItemX = Bucket->Head; ItemX; ItemX = ItemX->DictNext)
        if (ItemX->ProcessId == ProcessId)
            return ItemX;
    return 0;
}

static inline FSP_PROCESS_BUFFER_ITEM *FspProcessBufferRemoveItemLocked(
    FSP_PROCESS_BUFFER_BUCKET *Bucket, HANDLE ProcessId)
{
    for (FSP_PROCESS_BUFFER_ITEM **P = &Bucket->Head; *P; P = &(*P)->DictNext)
        if ((*P)->ProcessId == ProcessId)
        {
            FSP_PROCESS_BUFFER_ITEM *Item = *P;
            *P = Item->DictNext;
            Item->DictNext = 0;
            return Item;
        }
    return 0;
}

static inline VOID FspProcessBufferReuseEntry(FSP_PROCESS_BUFFER_LIST_ENTRY *BufferEntry)
{
    FSP_PROCESS_BUFFER_ITEM *Item = BufferEntry->Item;

    if (0 == ReadAcquire(&Item->Collected))
    {
        ExInterlockedPushEntrySList(&Item->FreeList, &BufferEntry->SListEntry, &Item->SListLock);
        FspProcessBufferItemDereference(Item);
    }
    else
    {
        if (0 != BufferEntry->Buffer)
        {
            SIZE_T BufferSize = 0;
            ZwFreeVirtualMemory(ZwCurrentProcess(), &BufferEntry->Buffer, &BufferSize, MEM_RELEASE);
        }
        FspFree(BufferEntry->RawSelf);
        FspProcessBufferItemDereference(Item);
    }
}

NTSTATUS FspProcessBufferInitialize(VOID)
{
    for (ULONG HashIndex = 0; ProcessBufferBucketCount > HashIndex; HashIndex++)
    {
        KeInitializeSpinLock(&ProcessBufferBuckets[HashIndex].Lock);
        ProcessBufferBuckets[HashIndex].Head = 0;
    }

    return PsSetCreateProcessNotifyRoutine(FspProcessBufferNotifyRoutine, FALSE);
}

VOID FspProcessBufferFinalize(VOID)
{
    PsSetCreateProcessNotifyRoutine(FspProcessBufferNotifyRoutine, TRUE);

    /*
     * Free any items in our process hash table.
     * Any virtual memory was released when the corresponding processes went away.
     */
    for (ULONG HashIndex = 0; ProcessBufferBucketCount > HashIndex; HashIndex++)
    {
        FSP_PROCESS_BUFFER_BUCKET *Bucket = &ProcessBufferBuckets[HashIndex];
        KIRQL Irql;
        FSP_PROCESS_BUFFER_ITEM *Head;

        KeAcquireSpinLock(&Bucket->Lock, &Irql);
        Head = Bucket->Head;
        Bucket->Head = 0;
        for (FSP_PROCESS_BUFFER_ITEM *Item = Head; Item; Item = Item->DictNext)
            WriteRelease(&Item->Collected, 1);
        KeReleaseSpinLock(&Bucket->Lock, Irql);

        for (FSP_PROCESS_BUFFER_ITEM *Item = Head, *DictNext; Item; Item = DictNext)
        {
            DictNext = Item->DictNext;

            /* 若所属进程在驱动卸载时仍存活，附着至其地址空间主动释放缓存的虚拟内存，避免 VA 残留 */
            PEPROCESS Process = 0;
            if (NT_SUCCESS(PsLookupProcessByProcessId(Item->ProcessId, &Process)))
            {
                if (STATUS_PENDING == PsGetProcessExitStatus(Process))
                {
                    PSLIST_ENTRY Flushed = ExInterlockedFlushSList(&Item->FreeList);
                    if (0 != Flushed)
                    {
                        KAPC_STATE ApcState;
                        BOOLEAN Attach = (Process != PsGetCurrentProcess());
                        if (Attach)
                            KeStackAttachProcess(Process, &ApcState);
                        while (0 != Flushed)
                        {
                            FSP_PROCESS_BUFFER_LIST_ENTRY *Entry =
                                CONTAINING_RECORD(Flushed, FSP_PROCESS_BUFFER_LIST_ENTRY, SListEntry);
                            Flushed = Flushed->Next;
                            if (0 != Entry->Buffer)
                            {
                                SIZE_T BufferSize = 0;
                                ZwFreeVirtualMemory(ZwCurrentProcess(), &Entry->Buffer, &BufferSize, MEM_RELEASE);
                            }
                            FspFree(Entry->RawSelf);
                        }
                        if (Attach)
                            KeUnstackDetachProcess(&ApcState);
                    }
                }
                ObDereferenceObject(Process);
            }

            FspProcessBufferItemDereference(Item);
        }
    }
}

static VOID FspProcessBufferNotifyRoutine(HANDLE ParentId, HANDLE ProcessId, BOOLEAN Create)
{
    if (!Create)
        FspProcessBufferCollect(ProcessId);
}

VOID FspProcessBufferCollect(HANDLE ProcessId)
{
    ULONG HashIndex = FspHashMixPointer(ProcessId) % ProcessBufferBucketCount;
    FSP_PROCESS_BUFFER_BUCKET *Bucket = &ProcessBufferBuckets[HashIndex];
    KIRQL Irql;
    FSP_PROCESS_BUFFER_ITEM *Item = 0;

    KeAcquireSpinLock(&Bucket->Lock, &Irql);
    Item = FspProcessBufferRemoveItemLocked(Bucket, ProcessId);
    if (0 != Item)
        WriteRelease(&Item->Collected, 1);
    KeReleaseSpinLock(&Bucket->Lock, Irql);

    if (0 != Item)
    {
        DEBUGLOG("pid=%ld", (ULONG)(UINT_PTR)ProcessId);
        FspProcessBufferItemDereference(Item);
    }
}

NTSTATUS FspProcessBufferAcquire(SIZE_T BufferSize, PVOID *PBufferCookie, PVOID *PBuffer)
{
    if (FspProcessBufferSizeMax >= BufferSize)
    {
        HANDLE ProcessId = SafeGetCurrentProcessId();
        ULONG HashIndex = FspHashMixPointer(ProcessId) % ProcessBufferBucketCount;
        FSP_PROCESS_BUFFER_BUCKET *Bucket = &ProcessBufferBuckets[HashIndex];
        KIRQL Irql;
        FSP_PROCESS_BUFFER_ITEM *Item = 0;
        FSP_PROCESS_BUFFER_LIST_ENTRY *BufferEntry = 0;
        NTSTATUS Result;

        KeAcquireSpinLock(&Bucket->Lock, &Irql);
        Item = FspProcessBufferLookupItemLocked(Bucket, ProcessId);
        if (0 != Item)
            InterlockedIncrement(&Item->RefCount);
        KeReleaseSpinLock(&Bucket->Lock, Irql);

        if (0 == Item)
        {
            FSP_PROCESS_BUFFER_ITEM *NewItem = FspProcessBufferAllocItem(ProcessId);
            if (0 == NewItem)
            {
                *PBufferCookie = 0;
                *PBuffer = 0;
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            KeAcquireSpinLock(&Bucket->Lock, &Irql);
            Item = FspProcessBufferLookupItemLocked(Bucket, ProcessId);
            if (0 == Item)
            {
                NewItem->DictNext = Bucket->Head;
                Bucket->Head = NewItem;
                Item = NewItem;
                NewItem = 0;
            }
            else
            {
                InterlockedIncrement(&Item->RefCount);
            }
            KeReleaseSpinLock(&Bucket->Lock, Irql);

            if (0 != NewItem)
                FspFree(NewItem->RawSelf);
        }

        /* 无锁弹出已缓存槽位（Item RefCount 已持有，归还时释放） */
        PSLIST_ENTRY Popped = ExInterlockedPopEntrySList(&Item->FreeList, &Item->SListLock);
        if (0 != Popped)
        {
            BufferEntry = CONTAINING_RECORD(Popped, FSP_PROCESS_BUFFER_LIST_ENTRY, SListEntry);
        }
        else
        {
            LONG Cap = FspProcessBufferCountMax;
            BOOLEAN Reserved = FALSE;
            for (;;)
            {
                LONG Cur = ReadAcquire(&Item->BufferCount);
                if (Cur >= Cap)
                    break;
                if (InterlockedCompareExchange(&Item->BufferCount, Cur + 1, Cur) == Cur)
                {
                    Reserved = TRUE;
                    break;
                }
            }

            if (!Reserved)
            {
                FspProcessBufferItemDereference(Item);
                goto alloc_no_reuse;
            }

            BufferEntry = FspProcessBufferAllocEntry(Item);
            if (0 == BufferEntry)
            {
                InterlockedDecrement(&Item->BufferCount);
                FspProcessBufferItemDereference(Item);
                *PBufferCookie = 0;
                *PBuffer = 0;
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }

        if (0 == BufferEntry->Buffer)
        {
            BufferSize = FspProcessBufferSizeMax;
            Result = ZwAllocateVirtualMemory(ZwCurrentProcess(),
                &BufferEntry->Buffer, 0, &BufferSize, MEM_COMMIT, PAGE_READWRITE);
            if (!NT_SUCCESS(Result))
            {
                /* failed to allocate actual buffer; reuse BufferEntry */
                FspProcessBufferReuseEntry(BufferEntry);

                *PBufferCookie = 0;
                *PBuffer = 0;
                return Result;
            }
        }

        *PBufferCookie = BufferEntry;
        *PBuffer = BufferEntry->Buffer;

        return STATUS_SUCCESS;
    }
    else
    {
    alloc_no_reuse:
        *PBufferCookie = 0;
        *PBuffer = 0;
        return ZwAllocateVirtualMemory(ZwCurrentProcess(),
            PBuffer, 0, &BufferSize, MEM_COMMIT, PAGE_READWRITE);
    }
}

VOID FspProcessBufferRelease(PVOID BufferCookie, PVOID Buffer)
{
    if (0 != BufferCookie)
    {
        FSP_PROCESS_BUFFER_LIST_ENTRY *BufferEntry = BufferCookie;

        ASSERT(Buffer == BufferEntry->Buffer);

        FspProcessBufferReuseEntry(BufferEntry);
    }
    else
    {
        SIZE_T BufferSize = 0;
        ZwFreeVirtualMemory(ZwCurrentProcess(), &Buffer, &BufferSize, MEM_RELEASE);
    }
}
