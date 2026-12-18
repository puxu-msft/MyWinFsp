/**
 * @file sys/ring.c
 *
 * [长期有效] FSP-Ring v2 (0x00020000) 内核态共享内存传输与卷级控制面扩展实现：
 *   - 共享 PendingCsq (Pull SQ) + LIFO 热工作线程唤醒 + 真异步乱序跨队列 CQE 完成；
 *   - 6 类高频操作路由：Read / Write (<= 1 MiB, 支持免 MDL 客户端安全直拷) / QueryInformation /
 *     FlushBuffers / SetInformation (Basic/Allocation/EndOfFile) / QueryDirectory (AuxArena 零裸指针零双读)；
 *   - SQE 语义透传：WriteThrough (FUA) / IoPriorityHint / PagingIo / TopLevel / CallerPid；
 *   - 卷级控制面扩展：FSP_IOCTL_INVALIDATE_FILE_CACHE（安全查表精准失效）与 FSP_IOCTL_VOL_DIAG_SNAPSHOT（零唤醒只读快照）。
 *
 * 硬不变式摘要：
 *   - RING-01: 内核私有权威布局与 PublishedSqTail；CQE 批量单次快照复制到内核栈逐字段校验，绝不 Double-Fetch；
 *              QueryDirectory 输出同样单次快照至内核私有缓冲后再解析，杜绝用户态 TOCTOU。
 *   - RING-02: StateAndGen 单字原子 CAS + CANCELING 独占过渡态 + 跨队列归还 DataSlotOwnerQueue 保障 IRP 唯一终结与槽安全归还。
 *   - RING-03: 免 MDL 写仅在客户端线程 PASSIVE_LEVEL 持 PublishRundown 下经 ProbeForRead + try/except 直拷至预留槽；
 *              任何跨线程延迟或回退路径必须在客户端线程先行 FspLockUserBuffer，绝不在非客户端进程解引用 UserBuffer。
 *   - RING-12: 全部内核分配使用 NonPagedPoolNx / FspAllocNonPaged，全版本兼容 HVCI。
 */

#include <sys/driver.h>
#include <ntintsafe.h>

#define FSP_RING_MAKE_STATE_GEN(State, Gen) \
    ((LONG)((((UINT32)(State) & 0xFFU) << 24) | ((UINT32)(Gen) & 0xFFFFFFU)))
#define FSP_RING_GET_STATE(Sg)              ((UINT32)(((UINT32)(Sg) >> 24) & 0xFFU))
#define FSP_RING_GET_GEN(Sg)                ((UINT32)((UINT32)(Sg) & 0xFFFFFFU))

#define FSP_RING_ENTRY_FREE                 0U
#define FSP_RING_ENTRY_PREPARING            1U
#define FSP_RING_ENTRY_INFLIGHT             2U
#define FSP_RING_ENTRY_COMPLETING           3U
#define FSP_RING_ENTRY_CANCELING            4U
#define FSP_RING_ENTRY_CANCELED_WAIT_CQE    5U
#define FSP_RING_ENTRY_CANCELING_CQE_SEEN   6U

#define FSP_RING_CQ_DRAIN_BATCH             8U
#define FSP_RING_SLOT_KIND_PRECOPIED        4U /* 仅内核内部 PendingCsq 标记：客户端已完成免 MDL 直拷且自带 DataSlot */

C_ASSERT(FSP_RING_ZERO_MDL_MAX_SIZE <= FSP_RING_SMALL_SLOT_SIZE);

#define FSP_RING_PRECOPY_TAG_BIT            0x80000000U
static inline PVOID FspRingPackPreCopyTag(UINT32 SlotKind, UINT32 OwnerQ, UINT32 SlotId)
{
    return (PVOID)(UINT_PTR)(FSP_RING_PRECOPY_TAG_BIT |
        ((SlotKind & 0x3U) << 24) |
        ((OwnerQ & 0xFFU) << 16) |
        (SlotId & 0xFFFFU));
}
static inline BOOLEAN FspRingUnpackPreCopyTag(
    PVOID Tag, UINT32 *PSlotKind, UINT32 *POwnerQ, UINT32 *PSlotId)
{
    UINT32 V = (UINT32)(UINT_PTR)Tag;
    if (0 == (V & FSP_RING_PRECOPY_TAG_BIT))
        return FALSE;
    *PSlotKind = (V >> 24) & 0x3U;
    *POwnerQ = (V >> 16) & 0xFFU;
    *PSlotId = V & 0xFFFFU;
    return TRUE;
}

typedef struct _FSP_RING_PEEK_FILTER
{
    BOOLEAN AllowSmall;
    BOOLEAN AllowLarge;
    BOOLEAN AllowAux;
    BOOLEAN SawIneligible;
} FSP_RING_PEEK_FILTER;

typedef struct _FSP_RING_INSERT_CTX
{
    UINT32 WakeWorkerId;
    BOOLEAN IsReinsert;
} FSP_RING_INSERT_CTX;

typedef struct _FSP_RING_INFLIGHT_ENTRY
{
    volatile LONG StateAndGen;
    UINT32 SlotIndex;
    UINT32 Generation;
    UINT32 ExpectedKind;
    UINT32 ExpectedLength;
    UINT32 DataSlotId;
    UINT32 DataSlotKind;
    UINT32 DataSlotOwnerQueue;
    UINT32 Pad0;
    UINT64 DataOffset;
    UINT64 RequestId;
    PIRP Irp;
} FSP_RING_INFLIGHT_ENTRY;

typedef __declspec(align(64)) struct _FSP_RING_QUEUE
{
    UINT32 QueueId;
    UINT32 Pad0;
    UINT64 QueueBaseOffset;
    UINT64 SmallSlotsBaseOffset;
    UINT64 LargeSlotsBaseOffset;
    UINT64 AuxSlotsBaseOffset;

    /* 共享区本工作线程内核指针（指向锁定非分页系统映射） */
    FSP_RING_QUEUE_HEADER *Header;
    FSP_RING_SQE *SqEntries;
    FSP_RING_CQE *CqEntries;

    /* SQ 写入串行化与内核私有权威游标 */
    KSPIN_LOCK SqLock;
    UINT32 LocalSqTail;
    volatile LONG PublishedSqTail;
    UINT32 LastSeenSqHead;

    /* CQ 弹出串行化（仅弹出快照至栈，绝不持锁调用 IoCompleteRequest） */
    KSPIN_LOCK CqLock;
    UINT32 LocalCqHead;
    UINT32 LastSeenCqTail;

    /* 本工作线程独立 O(1) 资源池（Inflight / SmallSlot / LargeSlot / AuxSlot） */
    KSPIN_LOCK PoolLock;
    FSP_RING_INFLIGHT_ENTRY *Inflight;
    UINT32 *FreeInflightStack;
    UINT32 FreeInflightTop;
    UINT32 *FreeSmallStack;
    UINT32 FreeSmallTop;
    UINT32 *FreeLargeStack;
    UINT32 FreeLargeTop;
    UINT32 *FreeAuxStack;
    UINT32 FreeAuxTop;

    /* 本工作线程内核私有自动复位唤醒事件（由 PendingLock 下 LIFO IdleStack 精确唤醒） */
    KEVENT WakeEvent;
    volatile LONG WaitSqActive;
    volatile LONG SlotReturnEpoch;
    BOOLEAN Initialized;

    /* 本工作线程独立热路径可观测计数器 */
    volatile LONG64 RingRequestsRouted;
    volatile LONG64 ReadRequestsRouted;
    volatile LONG64 WriteRequestsRouted;
    volatile LONG64 QueryInfoRequestsRouted;
    volatile LONG64 FlushRequestsRouted;
    volatile LONG64 SetInfoRequestsRouted;
    volatile LONG64 QueryDirRequestsRouted;
    volatile LONG64 RingCompletions;
    volatile LONG64 RingCancelled;
    volatile LONG64 DoorbellCalls;
    volatile LONG64 FastIoDoorbellCalls;
    volatile LONG64 SlotExhausted;
    volatile LONG64 StaleCqeDropped;
    volatile LONG64 InvalidCqeDropped;
    volatile LONG64 UserWakeupsSignaled;
    volatile LONG64 KernelWakeupsSignaled;
    volatile LONG64 CrossQueueCqeCompletions;
    volatile LONG ActiveInflight;
} FSP_RING_QUEUE;

typedef struct _FSP_RING_SESSION
{
    PDEVICE_OBJECT FsvolDeviceObject;
    PEPROCESS OwnerProcess;
    HANDLE OwnerProcessId;

    /* 显式会话对象引用计数（初值 1 归属卷绑定；异步工作项额外持有 1；归零才 FspFree） */
    volatile LONG SessionRefCount;

    /* 会话状态 */
    volatile LONG State;
    volatile LONG Faulted;
    volatile LONG StopRequested;
    volatile LONG ProcessExited;
    volatile LONG AsyncCleanupQueued;

    /* 共享可取消提交队列（Pull SQ）+ 锁内原子 LIFO 空闲工作线程栈（均受 PendingLock 保护，零嵌套锁） */
    KSPIN_LOCK PendingLock;
    LIST_ENTRY PendingList;
    IO_CSQ PendingCsq;
    volatile LONG PendingCount;
    BOOLEAN PendingStopped;
    UINT32 IdleStack[FSP_RING_MAX_QUEUES];
    volatile LONG IdleTop;
    volatile LONG ActiveWorkers;
    BOOLEAN WorkerIsIdle[FSP_RING_MAX_QUEUES];
    KEVENT StopWaitEvent;

    /* 预分配嵌入式异步清理工作项 */
    WORK_QUEUE_ITEM AsyncCleanupWorkItem;

    /* 非分页 Pending CSQ 异步取消离线收尾队列 + 预分配 IO_WORKITEM（零池分配、DISPATCH_LEVEL 零分页访问） */
    KSPIN_LOCK CancelListLock;
    LIST_ENTRY CancelList;
    PIO_WORKITEM CancelIoWorkItem;
    BOOLEAN CancelWorkQueued;

    /* 共享内存 Section / 锁定内核视图 / 用户态视图 */
    PVOID SectionObject;
    PVOID KernelSectionView;
    SIZE_T SectionSize;
    PMDL SectionMdl;
    PVOID KernelViewBase;
    PVOID UserViewBase;

    /* 内核私有权威布局参数（RING-01，绝不从共享内存反读） */
    UINT32 Epoch;
    UINT32 QueueCount;
    UINT32 SqCapacity;
    UINT32 SqMask;
    UINT32 CqCapacity;
    UINT32 CqMask;
    UINT32 SmallSlotCount;
    UINT32 LargeSlotCount;
    UINT32 AuxSlotCount;
    UINT32 MaxInflight;
    UINT32 MaxPullBatch;
    UINT64 QueueStride;
    UINT64 HeaderOffset;
    UINT64 StatsOffset;
    UINT64 SqOffset;
    UINT64 CqOffset;
    UINT64 SmallSlotsOffset;
    UINT64 LargeSlotsOffset;
    UINT64 AuxSlotsOffset;

    /* 全局只读统计镜像指针（Queue 0 Page 0）与会话级计数器（64B 独立缓存行防 False Sharing） */
    FSP_RING_STATS *SharedStats;
    volatile LONG64 FallbackCount;
    volatile LONG PreferredPreCopyQueue;
    UINT64 BaseZeroMdlWriteHits;
    UINT64 BaseZeroMdlWriteFallbacks;
    __declspec(align(64)) volatile LONG TotalActiveInflight;
    volatile LONG AsyncInflightPeak;

    /* 轻量级守护进程存活/故障看门狗线程（热路径零唤醒） */
    KEVENT WatchdogStopEvent;
    KEVENT FaultedEvent;
    PETHREAD WatchdogThreadObject;

    /* 独立工作线程切片数组 [0..QueueCount-1]（显式对齐至 64 B） */
    PVOID QueuesRaw;
    FSP_RING_QUEUE *Queues;
} FSP_RING_SESSION;

static VOID FspRingVolumeDetachInternal(
    PDEVICE_OBJECT FsvolDeviceObject,
    PVOID TargetSession,
    BOOLEAN CancelIrps,
    FSP_RING_STATS *OutFinalStats);

static VOID FspRingAsyncCleanupWork(PVOID Context);
static ULONG FspRingPullBatchForWorker(FSP_RING_SESSION *Session, FSP_RING_QUEUE *Queue);

/* ==================== 热路径无全局锁 Cache-Aware Rundown 引用获取 ==================== */

static inline FSP_RING_SESSION *FspRingAcquirePublishRef(FSP_FSVOL_DEVICE_EXTENSION *Ext)
{
    if (0 == ReadPointerAcquire((PVOID volatile *)&Ext->RingSession))
        return 0;

    PEX_RUNDOWN_REF_CACHE_AWARE Rundown = Ext->RingPublishRundown;
    if (0 == Rundown || !ExAcquireRundownProtectionCacheAware(Rundown))
        return 0;

    FSP_RING_SESSION *Session = (FSP_RING_SESSION *)ReadPointerAcquire((PVOID volatile *)&Ext->RingSession);
    if (0 == Session)
    {
        ExReleaseRundownProtectionCacheAware(Rundown);
        return 0;
    }
    return Session;
}

static inline VOID FspRingReleasePublishRef(FSP_FSVOL_DEVICE_EXTENSION *Ext)
{
    ExReleaseRundownProtectionCacheAware(Ext->RingPublishRundown);
}

static inline FSP_RING_SESSION *FspRingAcquireDoorbellRef(FSP_FSVOL_DEVICE_EXTENSION *Ext)
{
    if (0 == ReadPointerAcquire((PVOID volatile *)&Ext->RingSession))
        return 0;

    PEX_RUNDOWN_REF_CACHE_AWARE Rundown = Ext->RingDoorbellRundown;
    if (0 == Rundown || !ExAcquireRundownProtectionCacheAware(Rundown))
        return 0;

    FSP_RING_SESSION *Session = (FSP_RING_SESSION *)ReadPointerAcquire((PVOID volatile *)&Ext->RingSession);
    if (0 == Session)
    {
        ExReleaseRundownProtectionCacheAware(Rundown);
        return 0;
    }
    return Session;
}

static inline VOID FspRingReleaseDoorbellRef(FSP_FSVOL_DEVICE_EXTENSION *Ext)
{
    ExReleaseRundownProtectionCacheAware(Ext->RingDoorbellRundown);
}

static VOID FspRingSessionAddRef(FSP_RING_SESSION *Session)
{
    InterlockedIncrement(&Session->SessionRefCount);
}

static VOID FspRingSessionRelease(FSP_RING_SESSION *Session)
{
    if (0 != InterlockedDecrement(&Session->SessionRefCount))
        return;

    if (0 != Session->Queues)
    {
        for (UINT32 q = 0; q < Session->QueueCount; q++)
        {
            FSP_RING_QUEUE *Q = &Session->Queues[q];
            if (0 != Q->Inflight)
                FspFree(Q->Inflight);
            if (0 != Q->FreeInflightStack)
                FspFree(Q->FreeInflightStack);
            if (0 != Q->FreeSmallStack)
                FspFree(Q->FreeSmallStack);
            if (0 != Q->FreeLargeStack)
                FspFree(Q->FreeLargeStack);
            if (0 != Q->FreeAuxStack)
                FspFree(Q->FreeAuxStack);
        }
        FspFree(Session->QueuesRaw);
    }

    if (0 != Session->CancelIoWorkItem)
    {
        IoFreeWorkItem(Session->CancelIoWorkItem);
        Session->CancelIoWorkItem = 0;
    }

    PDEVICE_OBJECT FsvolDeviceObject = Session->FsvolDeviceObject;
    FspFree(Session);

    if (0 != FsvolDeviceObject)
        FspDeviceDereference(FsvolDeviceObject);
}

/* 零动态分配排队嵌入式异步清理工作项，并持有独立 SessionRefCount 防并发 DETACH UAF */
static VOID FspRingQueueAsyncCleanup(FSP_RING_SESSION *Session)
{
    if (0 != InterlockedCompareExchange(&Session->AsyncCleanupQueued, 1, 0))
        return;

    if (FspDeviceReference(Session->FsvolDeviceObject))
    {
        FspRingSessionAddRef(Session);
        ExInitializeWorkItem(&Session->AsyncCleanupWorkItem, FspRingAsyncCleanupWork, Session);
        ExQueueWorkItem(&Session->AsyncCleanupWorkItem, DelayedWorkQueue);
    }
}

static VOID FspRingWakeAllQueuesForStop(FSP_RING_SESSION *Session)
{
    KeSetEvent(&Session->StopWaitEvent, IO_NO_INCREMENT, FALSE);
    if (0 == Session->Queues)
        return;

    for (UINT32 q = 0; q < Session->QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        if (!Q->Initialized)
            continue;
        KeSetEvent(&Q->WakeEvent, IO_NO_INCREMENT, FALSE);
    }
}

/* 统一排空序（RING2C-03）：先停全局发布 -> 同步 PendingLock 与全队列 SqLock 栅栏 -> 再对外暴露 DRAINING 并唤醒全部工作线程 */
static VOID FspRingBeginDrainAllQueues(FSP_RING_SESSION *Session)
{
    KIRQL Irql;

    InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);

    KeAcquireSpinLock(&Session->PendingLock, &Irql);
    KeReleaseSpinLock(&Session->PendingLock, Irql);

    if (0 != Session->Queues)
    {
        for (UINT32 q = 0; q < Session->QueueCount; q++)
        {
            FSP_RING_QUEUE *Q = &Session->Queues[q];
            if (!Q->Initialized)
                continue;
            KeAcquireSpinLock(&Q->SqLock, &Irql);
            KeReleaseSpinLock(&Q->SqLock, Irql);
        }

        for (UINT32 q = 0; q < Session->QueueCount; q++)
        {
            FSP_RING_QUEUE *Q = &Session->Queues[q];
            if (!Q->Initialized)
                continue;
            if (0 != Q->Header)
                InterlockedCompareExchange(&Q->Header->KernelState,
                    FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
        }
    }

    FspRingWakeAllQueuesForStop(Session);
}

/* 将会话置入有界故障态并唤醒所有工作线程与看门狗（可安全在 <= DISPATCH_LEVEL 调用） */
static VOID FspRingEnterFaulted(FSP_RING_SESSION *Session)
{
    InterlockedExchange(&Session->Faulted, 1);
    InterlockedExchange(&Session->State, FSP_RING_STATE_FAULTED);
    if (0 != Session->Queues)
    {
        for (UINT32 q = 0; q < Session->QueueCount; q++)
        {
            FSP_RING_QUEUE *Q = &Session->Queues[q];
            if (!Q->Initialized)
                continue;
            if (0 != Q->Header)
                InterlockedExchange(&Q->Header->KernelState, FSP_RING_STATE_FAULTED);
        }
    }
    FspRingWakeAllQueuesForStop(Session);
    KeSetEvent(&Session->FaultedEvent, IO_NO_INCREMENT, FALSE);
}

/* 校验单次快照 LocalCqe 全部基础与操作体保留字段为 0（覆盖 v2 全部 6 类操作） */
static BOOLEAN FspRingValidateCqeLayout(const FSP_RING_CQE *Cqe)
{
    if (0 != Cqe->Reserved0 ||
        0 != (Cqe->Flags & ~FSP_RING_CQE_FLAG_HAS_FILE_INFO))
        return FALSE;

    if (FspFsctlTransactReadKind == Cqe->Kind ||
        FspFsctlTransactQueryDirectoryKind == Cqe->Kind)
    {
        for (UINT32 i = 0; i < 12; i++)
            if (0 != Cqe->Op.Read.Reserved[i])
                return FALSE;
        return TRUE;
    }
    if (FspFsctlTransactWriteKind == Cqe->Kind ||
        FspFsctlTransactQueryInformationKind == Cqe->Kind ||
        FspFsctlTransactFlushBuffersKind == Cqe->Kind ||
        FspFsctlTransactSetInformationKind == Cqe->Kind)
    {
        for (UINT32 i = 0; i < 3; i++)
            if (0 != Cqe->Op.Write.Reserved[i])
                return FALSE;
        return TRUE;
    }
    return FALSE;
}

static inline VOID FspRingTrackInflightPeak(FSP_RING_SESSION *Session, LONG CurTotal)
{
    if (CurTotal <= ReadNoFence(&Session->AsyncInflightPeak))
        return;
    for (;;)
    {
        LONG Peak = ReadAcquire(&Session->AsyncInflightPeak);
        if (CurTotal <= Peak)
            return;
        if (InterlockedCompareExchange(&Session->AsyncInflightPeak, CurTotal, Peak) == Peak)
            return;
    }
}

static VOID FspRingSumVolZeroMdlStats(
    FSP_FSVOL_DEVICE_EXTENSION *Ext,
    PUINT64 PHits,
    PUINT64 PFallbacks)
{
    UINT64 Hits = 0;
    UINT64 Fallbacks = 0;
    for (UINT32 i = 0; i < 8U; i++)
    {
        Hits += (UINT64)InterlockedCompareExchange64(&Ext->DiagCpuSlots[i].ZeroMdlWriteHits, 0, 0);
        Fallbacks += (UINT64)InterlockedCompareExchange64(&Ext->DiagCpuSlots[i].ZeroMdlWriteFallbacks, 0, 0);
    }
    if (0 != PHits)
        *PHits = Hits;
    if (0 != PFallbacks)
        *PFallbacks = Fallbacks;
}

static BOOLEAN FspRingIsPowerOfTwo(UINT32 Value)
{
    return 0 != Value && 0 == (Value & (Value - 1));
}

static VOID FspRingSnapshotStats(FSP_RING_SESSION *Session, FSP_RING_STATS *OutStats)
{
    RtlZeroMemory(OutStats, sizeof(*OutStats));
    OutStats->FallbackCount = (UINT64)InterlockedCompareExchange64(&Session->FallbackCount, 0, 0);
    OutStats->AsyncInflightPeak = (UINT32)ReadAcquire(&Session->AsyncInflightPeak);
    OutStats->QueueCount = Session->QueueCount;

    if (0 != Session->FsvolDeviceObject)
    {
        UINT64 VolHits = 0, VolFallbacks = 0;
        FspRingSumVolZeroMdlStats(
            FspFsvolDeviceExtension(Session->FsvolDeviceObject),
            &VolHits, &VolFallbacks);
        OutStats->ZeroMdlWriteHits = (VolHits >= Session->BaseZeroMdlWriteHits) ?
            (VolHits - Session->BaseZeroMdlWriteHits) : 0ULL;
        OutStats->ZeroMdlWriteFallbacks = (VolFallbacks >= Session->BaseZeroMdlWriteFallbacks) ?
            (VolFallbacks - Session->BaseZeroMdlWriteFallbacks) : 0ULL;
    }

    if (0 == Session->Queues)
        return;

    for (UINT32 q = 0; q < Session->QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        KIRQL Irql;
        UINT32 SmallInUse;
        UINT32 LargeInUse;
        UINT32 AuxInUse;

        KeAcquireSpinLock(&Q->PoolLock, &Irql);
        SmallInUse = Session->SmallSlotCount - Q->FreeSmallTop;
        LargeInUse = Session->LargeSlotCount - Q->FreeLargeTop;
        AuxInUse = Session->AuxSlotCount - Q->FreeAuxTop;
        KeReleaseSpinLock(&Q->PoolLock, Irql);

        UINT64 qRouted = (UINT64)InterlockedCompareExchange64(&Q->RingRequestsRouted, 0, 0);
        if (q < FSP_RING_MAX_QUEUES)
            OutStats->QueueRouted[q] = qRouted;

        OutStats->RingRequestsRouted += qRouted;
        OutStats->ReadRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->ReadRequestsRouted, 0, 0);
        OutStats->WriteRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->WriteRequestsRouted, 0, 0);
        OutStats->QueryInfoRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->QueryInfoRequestsRouted, 0, 0);
        OutStats->FlushRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->FlushRequestsRouted, 0, 0);
        OutStats->SetInfoRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->SetInfoRequestsRouted, 0, 0);
        OutStats->QueryDirRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->QueryDirRequestsRouted, 0, 0);
        OutStats->RingCompletions += (UINT64)InterlockedCompareExchange64(&Q->RingCompletions, 0, 0);
        OutStats->RingCancelled += (UINT64)InterlockedCompareExchange64(&Q->RingCancelled, 0, 0);
        OutStats->DoorbellCalls += (UINT64)InterlockedCompareExchange64(&Q->DoorbellCalls, 0, 0);
        OutStats->FastIoDoorbellCalls += (UINT64)InterlockedCompareExchange64(&Q->FastIoDoorbellCalls, 0, 0);
        OutStats->SlotExhausted += (UINT64)InterlockedCompareExchange64(&Q->SlotExhausted, 0, 0);
        OutStats->StaleCqeDropped += (UINT64)InterlockedCompareExchange64(&Q->StaleCqeDropped, 0, 0);
        OutStats->InvalidCqeDropped += (UINT64)InterlockedCompareExchange64(&Q->InvalidCqeDropped, 0, 0);
        OutStats->UserWakeupsSignaled += (UINT64)InterlockedCompareExchange64(&Q->UserWakeupsSignaled, 0, 0);
        OutStats->KernelWakeupsSignaled += (UINT64)InterlockedCompareExchange64(&Q->KernelWakeupsSignaled, 0, 0);
        OutStats->CrossQueueCqeCompletions += (UINT64)InterlockedCompareExchange64(&Q->CrossQueueCqeCompletions, 0, 0);
        OutStats->ActiveInflight += (UINT32)InterlockedCompareExchange(&Q->ActiveInflight, 0, 0);
        OutStats->SmallSlotsInUse += SmallInUse;
        OutStats->LargeSlotsInUse += LargeInUse;
        OutStats->AuxSlotsInUse += AuxInUse;
    }
}

VOID FspRingSnapshotVolumeStats(
    PDEVICE_OBJECT FsvolDeviceObject,
    PUINT32 PRingAttached,
    PLONG PKernelState,
    FSP_RING_STATS *OutStats)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (0 != OutStats)
        RtlZeroMemory(OutStats, sizeof(*OutStats));
    if (0 != PRingAttached)
        *PRingAttached = 0;
    if (0 != PKernelState)
        *PKernelState = FSP_RING_STATE_DETACHED;

    if (!Ext->InitDoneRing)
        return;

    FSP_RING_SESSION *Session = FspRingAcquirePublishRef(Ext);
    if (0 == Session)
        return;

    if (0 != PRingAttached)
        *PRingAttached = 1;
    if (0 != PKernelState)
        *PKernelState = ReadAcquire(&Session->State);
    if (0 != OutStats)
        FspRingSnapshotStats(Session, OutStats);

    FspRingReleasePublishRef(Ext);
}

static VOID FspRingMirrorStats(FSP_RING_SESSION *Session)
{
    if (0 != Session->SharedStats)
    {
        FSP_RING_STATS Snap;
        FspRingSnapshotStats(Session, &Snap);
        RtlCopyMemory(Session->SharedStats, &Snap, sizeof(Snap));
    }
}

/* ==================== 共享 PendingCsq (Pull SQ) + LIFO 空闲工作线程栈 ==================== */

/* RING2D-01：DISPATCH_LEVEL 零分页访问——仅读取 FspRingTryPostIrp 在 PASSIVE_LEVEL 固化于非分页 IRP 头部的槽类型 */
static inline UINT32 FspRingGetIrpSlotKind(PIRP Irp)
{
    return FspIrpTimestamp(Irp);
}

static NTSTATUS FspRingPendingInsertIrpEx(PIO_CSQ Csq, PIRP Irp, PVOID InsertContext)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, PendingCsq);
    FSP_RING_INSERT_CTX *Ctx = (FSP_RING_INSERT_CTX *)InsertContext;

    if (0 != Ctx)
        Ctx->WakeWorkerId = FSP_RING_QUEUE_ALL;

    if (Session->PendingStopped || FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
        return STATUS_CANCELLED;

    InsertTailList(&Session->PendingList, &Irp->Tail.Overlay.ListEntry);
    LONG newPending = InterlockedIncrement(&Session->PendingCount);

    /* 首次入队时为该 IRP 建立 Session 强引用与统一未完成计数（重插直接延续原持有权，严格守恒） */
    if (0 == Ctx || !Ctx->IsReinsert)
    {
        FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
        FspRingSessionAddRef(Session);
        InterlockedIncrement(&Ext->RingInFlightAll);
    }

    /* 在同一 PendingLock 下按 LIFO 决定是否唤醒 1 名最近刚热过的空闲工作线程：
     * - 轻载/QD1：ActiveWorkers==0 时仅唤醒栈顶 1 核（持续热 Cache，零额外唤醒）；
     * - 饱和态：当全部工作线程已活跃 (IdleTop==0) 时客户端零 KeSetEvent，彻底消除 2C 客户端唤醒风暴；
     * - 并发爬坡/大块：PendingCount > ActiveWorkers 或 >64 KiB 大块立即按需拉起 1 名空闲核并行。 */
    if (0 != Ctx && Session->IdleTop > 0)
    {
        BOOLEAN IsLarge = (FSP_RING_SLOT_KIND_LARGE == FspRingGetIrpSlotKind(Irp));
        LONG active = Session->ActiveWorkers;
        if (0 == active || newPending > active || IsLarge)
        {
            LONG idx = InterlockedDecrement(&Session->IdleTop);
            UINT32 w = Session->IdleStack[idx];
            Session->WorkerIsIdle[w] = FALSE;
            InterlockedIncrement(&Session->ActiveWorkers);
            Ctx->WakeWorkerId = w;
        }
    }

    return STATUS_SUCCESS;
}

static VOID FspRingPendingRemoveIrp(PIO_CSQ Csq, PIRP Irp)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, PendingCsq);
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
    InterlockedDecrement(&Session->PendingCount);
}

static VOID FspRingReturnDataSlot(
    FSP_RING_SESSION *Session,
    UINT32 OwnerQueueId,
    UINT32 DataSlotKind,
    UINT32 DataSlotId)
{
    if (FSP_RING_SLOT_KIND_NONE == DataSlotKind ||
        FSP_RING_SLOT_NONE == DataSlotId ||
        0 == Session->Queues ||
        OwnerQueueId >= Session->QueueCount)
        return;

    FSP_RING_QUEUE *OwnerQ = &Session->Queues[OwnerQueueId];
    KIRQL Irql;

    KeAcquireSpinLock(&OwnerQ->PoolLock, &Irql);
    if (FSP_RING_SLOT_KIND_SMALL == DataSlotKind && DataSlotId < Session->SmallSlotCount)
        OwnerQ->FreeSmallStack[OwnerQ->FreeSmallTop++] = DataSlotId;
    else if (FSP_RING_SLOT_KIND_LARGE == DataSlotKind && DataSlotId < Session->LargeSlotCount)
        OwnerQ->FreeLargeStack[OwnerQ->FreeLargeTop++] = DataSlotId;
    else if (FSP_RING_SLOT_KIND_AUX == DataSlotKind && DataSlotId < Session->AuxSlotCount)
        OwnerQ->FreeAuxStack[OwnerQ->FreeAuxTop++] = DataSlotId;
    KeReleaseSpinLock(&OwnerQ->PoolLock, Irql);

    InterlockedIncrement(&OwnerQ->SlotReturnEpoch);
}

static VOID FspRingReleasePreCopySlotFromIrp(FSP_RING_SESSION *Session, PIRP Irp)
{
    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
    if (0 == Request)
        return;

    PVOID Tag = FspIopRequestContext(Request, FspIopRequestExtraContext);
    UINT32 SlotKind = 0, OwnerQ = 0, SlotId = 0;
    if (FspRingUnpackPreCopyTag(Tag, &SlotKind, &OwnerQ, &SlotId))
    {
        FspIopRequestContext(Request, FspIopRequestExtraContext) = 0;
        FspRingReturnDataSlot(Session, OwnerQ, SlotKind, SlotId);
    }
}

static PIRP FspRingPendingPeekNextIrp(PIO_CSQ Csq, PIRP Irp, PVOID PeekContext)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, PendingCsq);
    FSP_RING_PEEK_FILTER *Filter = (FSP_RING_PEEK_FILTER *)PeekContext;
    PLIST_ENTRY Head = &Session->PendingList;
    PLIST_ENTRY Entry = (0 == Irp) ? Head->Flink : Irp->Tail.Overlay.ListEntry.Flink;

    while (Entry != Head)
    {
        PIRP Cand = CONTAINING_RECORD(Entry, IRP, Tail.Overlay.ListEntry);
        if (0 == Filter)
            return Cand;

        UINT32 SlotKind = FspRingGetIrpSlotKind(Cand);
        if (FSP_RING_SLOT_KIND_NONE == SlotKind ||
            FSP_RING_SLOT_KIND_PRECOPIED == SlotKind ||
            (FSP_RING_SLOT_KIND_SMALL == SlotKind && Filter->AllowSmall) ||
            (FSP_RING_SLOT_KIND_LARGE == SlotKind && Filter->AllowLarge) ||
            (FSP_RING_SLOT_KIND_AUX == SlotKind && Filter->AllowAux))
        {
            return Cand;
        }

        Filter->SawIneligible = TRUE;
        Entry = Entry->Flink;
    }

    return 0;
}

_IRQL_raises_(DISPATCH_LEVEL)
static VOID FspRingPendingAcquireLock(PIO_CSQ Csq, _At_(*PIrql, _IRQL_saves_) PKIRQL PIrql)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, PendingCsq);
    KeAcquireSpinLock(&Session->PendingLock, PIrql);
}

_IRQL_requires_(DISPATCH_LEVEL)
static VOID FspRingPendingReleaseLock(PIO_CSQ Csq, _IRQL_restores_ KIRQL Irql)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, PendingCsq);
    KeReleaseSpinLock(&Session->PendingLock, Irql);
}

/* 仅在 PASSIVE_LEVEL 执行：归还分页 Request 上的预拷槽、扣减未完成计数、完成取消 IRP 并释放 Session 引用 */
static VOID FspRingFinishCanceledPendingIrpPassive(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *CountQueue,
    PIRP Irp)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);

    FspRingReleasePreCopySlotFromIrp(Session, Irp);
    if (0 != CountQueue)
        InterlockedIncrement64(&CountQueue->RingCancelled);
    else if (0 != Session->Queues && Session->Queues[0].Initialized)
        InterlockedIncrement64(&Session->Queues[0].RingCancelled);
    InterlockedDecrement(&Ext->RingInFlightAll);
    FspIopCompleteCanceledIrp(Irp);
    FspRingSessionRelease(Session);
}

static VOID FspRingCancelWorkRoutine(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    FSP_RING_SESSION *Session = (FSP_RING_SESSION *)Context;

    for (;;)
    {
        KIRQL Irql;
        PIRP Irp = 0;

        KeAcquireSpinLock(&Session->CancelListLock, &Irql);
        if (IsListEmpty(&Session->CancelList))
        {
            Session->CancelWorkQueued = FALSE;
            KeReleaseSpinLock(&Session->CancelListLock, Irql);
            break;
        }
        PLIST_ENTRY Entry = RemoveHeadList(&Session->CancelList);
        Irp = CONTAINING_RECORD(Entry, IRP, Tail.Overlay.ListEntry);
        KeReleaseSpinLock(&Session->CancelListLock, Irql);

        FspRingFinishCanceledPendingIrpPassive(Session, 0, Irp);
    }

    FspRingSessionRelease(Session);
}

static VOID FspRingPendingCompleteCanceledIrp(PIO_CSQ Csq, PIRP Irp)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, PendingCsq);

    if (PASSIVE_LEVEL == KeGetCurrentIrql())
    {
        FspRingFinishCanceledPendingIrpPassive(Session, 0, Irp);
        return;
    }

    /* DISPATCH_LEVEL / APC_LEVEL：绝不访问分页 Request 或调用分页 FspIopCompleteCanceledIrp；
     * 仅触碰非分页 IRP 链表节点与预分配 IO_WORKITEM，零池分配投递至 PASSIVE_LEVEL 完成并释放 Session 引用。 */
    KIRQL Irql;
    BOOLEAN NeedQueue = FALSE;

    KeAcquireSpinLock(&Session->CancelListLock, &Irql);
    InsertTailList(&Session->CancelList, &Irp->Tail.Overlay.ListEntry);
    if (!Session->CancelWorkQueued)
    {
        Session->CancelWorkQueued = TRUE;
        NeedQueue = TRUE;
        FspRingSessionAddRef(Session);
    }
    KeReleaseSpinLock(&Session->CancelListLock, Irql);

    if (NeedQueue)
        IoQueueWorkItem(Session->CancelIoWorkItem, FspRingCancelWorkRoutine, DelayedWorkQueue, Session);
}

/* 必须在持有 Session->PendingLock 时调用：检查队列中是否存在匹配当前槽位过滤器的待处理 IRP */
static BOOLEAN FspRingHasEligiblePendingLocked(
    FSP_RING_SESSION *Session,
    BOOLEAN AllowSmall,
    BOOLEAN AllowLarge,
    BOOLEAN AllowAux)
{
    PLIST_ENTRY Head = &Session->PendingList;
    for (PLIST_ENTRY Entry = Head->Flink; Entry != Head; Entry = Entry->Flink)
    {
        PIRP Cand = CONTAINING_RECORD(Entry, IRP, Tail.Overlay.ListEntry);
        UINT32 SlotKind = FspRingGetIrpSlotKind(Cand);
        if (FSP_RING_SLOT_KIND_NONE == SlotKind ||
            FSP_RING_SLOT_KIND_PRECOPIED == SlotKind ||
            (FSP_RING_SLOT_KIND_SMALL == SlotKind && AllowSmall) ||
            (FSP_RING_SLOT_KIND_LARGE == SlotKind && AllowLarge) ||
            (FSP_RING_SLOT_KIND_AUX == SlotKind && AllowAux))
            return TRUE;
    }
    return FALSE;
}

/* 必须在持有 Session->PendingLock 时调用：将指定工作线程从 LIFO IdleStack 摘除（保序） */
static VOID FspRingRemoveWorkerFromIdleLocked(FSP_RING_SESSION *Session, UINT32 QueueId)
{
    if (!Session->WorkerIsIdle[QueueId])
        return;

    LONG top = Session->IdleTop;
    for (LONG i = 0; i < top; i++)
    {
        if (Session->IdleStack[i] == QueueId)
        {
            for (LONG j = i; j + 1 < top; j++)
                Session->IdleStack[j] = Session->IdleStack[j + 1];
            InterlockedDecrement(&Session->IdleTop);
            break;
        }
    }
    Session->WorkerIsIdle[QueueId] = FALSE;
    InterlockedIncrement(&Session->ActiveWorkers);
}

static VOID FspRingCancelPendingIrps(FSP_RING_SESSION *Session)
{
    KIRQL Irql;

    KeAcquireSpinLock(&Session->PendingLock, &Irql);
    Session->PendingStopped = TRUE;
    KeReleaseSpinLock(&Session->PendingLock, Irql);

    PIRP Irp;
    while (0 != (Irp = IoCsqRemoveNextIrp(&Session->PendingCsq, 0)))
    {
        FspRingFinishCanceledPendingIrpPassive(Session, 0, Irp);
    }
}

/* ==================== 每队列独立资源池：一次性预留与跨队列安全释放 (RING-02) ==================== */

static BOOLEAN FspRingTryReserveDataSlotAnyQueue(
    FSP_RING_SESSION *Session,
    UINT32 SlotKind,
    UINT32 *POwnerQ,
    UINT32 *PSlotId,
    UINT64 *PDataOffset)
{
    /* 优先从 LIFO 栈顶即将唤醒的热工作线程队列借槽，实现同队列 L2 亲和与单把 PoolLock 归还 */
    UINT32 StartQ = ((UINT32)ReadNoFence(&Session->PreferredPreCopyQueue)) % Session->QueueCount;
    for (UINT32 n = 0; n < Session->QueueCount; n++)
    {
        UINT32 q = (StartQ + n) % Session->QueueCount;
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        KIRQL Irql;

        KeAcquireSpinLock(&Q->PoolLock, &Irql);
        if (FSP_RING_SLOT_KIND_SMALL == SlotKind && 0 < Q->FreeSmallTop)
        {
            UINT32 id = Q->FreeSmallStack[--Q->FreeSmallTop];
            KeReleaseSpinLock(&Q->PoolLock, Irql);
            *POwnerQ = q;
            *PSlotId = id;
            *PDataOffset = Q->SmallSlotsBaseOffset + (UINT64)id * FSP_RING_SMALL_SLOT_SIZE;
            return TRUE;
        }
        if (FSP_RING_SLOT_KIND_LARGE == SlotKind && 0 < Q->FreeLargeTop)
        {
            UINT32 id = Q->FreeLargeStack[--Q->FreeLargeTop];
            KeReleaseSpinLock(&Q->PoolLock, Irql);
            *POwnerQ = q;
            *PSlotId = id;
            *PDataOffset = Q->LargeSlotsBaseOffset + (UINT64)id * FSP_RING_LARGE_SLOT_SIZE;
            return TRUE;
        }
        KeReleaseSpinLock(&Q->PoolLock, Irql);
    }
    return FALSE;
}

static BOOLEAN FspRingReserveEntryForPreCopied(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    UINT32 Kind,
    UINT32 Length,
    UINT32 DataSlotKind,
    UINT32 DataSlotOwnerQ,
    UINT32 DataSlotId,
    FSP_RING_INFLIGHT_ENTRY **PEntry)
{
    KIRQL Irql;
    FSP_RING_QUEUE *OwnerQ = &Session->Queues[DataSlotOwnerQ];
    UINT64 DataOffset = (FSP_RING_SLOT_KIND_SMALL == DataSlotKind) ?
        (OwnerQ->SmallSlotsBaseOffset + (UINT64)DataSlotId * FSP_RING_SMALL_SLOT_SIZE) :
        (OwnerQ->LargeSlotsBaseOffset + (UINT64)DataSlotId * FSP_RING_LARGE_SLOT_SIZE);

    *PEntry = 0;

    KeAcquireSpinLock(&Queue->PoolLock, &Irql);
    if (0 == Queue->FreeInflightTop)
    {
        KeReleaseSpinLock(&Queue->PoolLock, Irql);
        return FALSE;
    }

    UINT32 EntryIdx = Queue->FreeInflightStack[--Queue->FreeInflightTop];
    FSP_RING_INFLIGHT_ENTRY *Entry = &Queue->Inflight[EntryIdx];
    Entry->Generation = (Entry->Generation + 1U) & 0xFFFFFFU;
    if (0 == Entry->Generation)
        Entry->Generation = 1U;
    Entry->ExpectedKind = Kind;
    Entry->ExpectedLength = Length;
    Entry->DataSlotId = DataSlotId;
    Entry->DataSlotKind = DataSlotKind;
    Entry->DataSlotOwnerQueue = DataSlotOwnerQ;
    Entry->DataOffset = DataOffset;
    Entry->RequestId = FspRingMakeRequestId(Session->Epoch, Queue->QueueId, Entry->Generation, EntryIdx);
    Entry->Irp = 0;
    InterlockedExchange(&Entry->StateAndGen,
        FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_PREPARING, Entry->Generation));
    KeReleaseSpinLock(&Queue->PoolLock, Irql);

    *PEntry = Entry;
    return TRUE;
}

static BOOLEAN FspRingReserveEntryAndSlot(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    UINT32 Kind,
    UINT32 Length,
    FSP_RING_INFLIGHT_ENTRY **PEntry)
{
    KIRQL Irql;
    UINT32 SlotKind = FSP_RING_SLOT_KIND_NONE;
    UINT32 DataSlotId = FSP_RING_SLOT_NONE;
    UINT64 DataOffset = 0;
    UINT32 EntryIdx;
    FSP_RING_INFLIGHT_ENTRY *Entry;

    *PEntry = 0;

    if ((FspFsctlTransactReadKind == Kind || FspFsctlTransactWriteKind == Kind) && 0 < Length)
    {
        if (Length <= FSP_RING_SMALL_SLOT_SIZE)
            SlotKind = FSP_RING_SLOT_KIND_SMALL;
        else if (Length <= FSP_RING_LARGE_SLOT_SIZE)
            SlotKind = FSP_RING_SLOT_KIND_LARGE;
        else
            return FALSE;
    }
    else if (FspFsctlTransactQueryDirectoryKind == Kind)
    {
        SlotKind = FSP_RING_SLOT_KIND_AUX;
    }

    KeAcquireSpinLock(&Queue->PoolLock, &Irql);

    if (0 == Queue->FreeInflightTop)
    {
        KeReleaseSpinLock(&Queue->PoolLock, Irql);
        return FALSE;
    }

    if (FSP_RING_SLOT_KIND_SMALL == SlotKind)
    {
        if (0 == Queue->FreeSmallTop)
        {
            KeReleaseSpinLock(&Queue->PoolLock, Irql);
            return FALSE;
        }
        DataSlotId = Queue->FreeSmallStack[--Queue->FreeSmallTop];
        DataOffset = Queue->SmallSlotsBaseOffset + (UINT64)DataSlotId * FSP_RING_SMALL_SLOT_SIZE;
    }
    else if (FSP_RING_SLOT_KIND_LARGE == SlotKind)
    {
        if (0 == Queue->FreeLargeTop)
        {
            KeReleaseSpinLock(&Queue->PoolLock, Irql);
            return FALSE;
        }
        DataSlotId = Queue->FreeLargeStack[--Queue->FreeLargeTop];
        DataOffset = Queue->LargeSlotsBaseOffset + (UINT64)DataSlotId * FSP_RING_LARGE_SLOT_SIZE;
    }
    else if (FSP_RING_SLOT_KIND_AUX == SlotKind)
    {
        if (0 == Queue->FreeAuxTop)
        {
            KeReleaseSpinLock(&Queue->PoolLock, Irql);
            return FALSE;
        }
        DataSlotId = Queue->FreeAuxStack[--Queue->FreeAuxTop];
        DataOffset = Queue->AuxSlotsBaseOffset + (UINT64)DataSlotId * FSP_RING_AUX_SLOT_SIZE;
    }

    EntryIdx = Queue->FreeInflightStack[--Queue->FreeInflightTop];
    Entry = &Queue->Inflight[EntryIdx];
    Entry->Generation = (Entry->Generation + 1U) & 0xFFFFFFU;
    if (0 == Entry->Generation)
        Entry->Generation = 1U;
    Entry->ExpectedKind = Kind;
    Entry->ExpectedLength = Length;
    Entry->DataSlotId = DataSlotId;
    Entry->DataSlotKind = SlotKind;
    Entry->DataSlotOwnerQueue = Queue->QueueId;
    Entry->DataOffset = DataOffset;
    Entry->RequestId = FspRingMakeRequestId(Session->Epoch, Queue->QueueId, Entry->Generation, EntryIdx);
    Entry->Irp = 0;
    InterlockedExchange(&Entry->StateAndGen,
        FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_PREPARING, Entry->Generation));

    KeReleaseSpinLock(&Queue->PoolLock, Irql);

    *PEntry = Entry;
    return TRUE;
}

static VOID FspRingReleaseEntryAndSlot(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    FSP_RING_INFLIGHT_ENTRY *Entry)
{
    KIRQL Irql;
    UINT32 DataSlotKind = Entry->DataSlotKind;
    UINT32 DataSlotId = Entry->DataSlotId;
    UINT32 DataSlotOwnerQ = Entry->DataSlotOwnerQueue;
    UINT32 SlotIndex = Entry->SlotIndex;
    UINT32 Gen = Entry->Generation;

    Entry->Irp = 0;
    Entry->DataSlotId = FSP_RING_SLOT_NONE;
    Entry->DataSlotKind = FSP_RING_SLOT_KIND_NONE;
    Entry->DataSlotOwnerQueue = Queue->QueueId;
    Entry->DataOffset = 0;
    Entry->ExpectedKind = 0;
    Entry->ExpectedLength = 0;

    BOOLEAN SameQueueSlot = (FSP_RING_SLOT_KIND_NONE != DataSlotKind && DataSlotOwnerQ == Queue->QueueId);

    KeAcquireSpinLock(&Queue->PoolLock, &Irql);

    InterlockedExchange(&Entry->StateAndGen, FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_FREE, Gen));
    if (SameQueueSlot)
    {
        if (FSP_RING_SLOT_KIND_SMALL == DataSlotKind && DataSlotId < Session->SmallSlotCount)
            Queue->FreeSmallStack[Queue->FreeSmallTop++] = DataSlotId;
        else if (FSP_RING_SLOT_KIND_LARGE == DataSlotKind && DataSlotId < Session->LargeSlotCount)
            Queue->FreeLargeStack[Queue->FreeLargeTop++] = DataSlotId;
        else if (FSP_RING_SLOT_KIND_AUX == DataSlotKind && DataSlotId < Session->AuxSlotCount)
            Queue->FreeAuxStack[Queue->FreeAuxTop++] = DataSlotId;
    }

    Queue->FreeInflightStack[Queue->FreeInflightTop++] = SlotIndex;

    KeReleaseSpinLock(&Queue->PoolLock, Irql);

    InterlockedIncrement(&Queue->SlotReturnEpoch);

    /* 若数据槽来自其他工作线程（如客户端免 MDL 跨队列预拷），在锁外独立叶锁归还目标队列 */
    if (!SameQueueSlot && FSP_RING_SLOT_KIND_NONE != DataSlotKind)
        FspRingReturnDataSlot(Session, DataSlotOwnerQ, DataSlotKind, DataSlotId);
}

/* ==================== Pull 批量拉取与本地 SQ 构造 (v1.3) ==================== */

/* 从共享 PendingCsq 为当前工作线程批量拉取 1..MaxPullBatch 条 IRP 并填入本工作线程私有 SQ/Slot。
 * 零嵌套自旋锁：PendingLock / PoolLock / SqLock 均按独立短临界区依次持有与释放；
 * 1 MiB 写数据拷贝在 PASSIVE_LEVEL 无锁状态下由本工作线程核执行（直入本核 L2/L3 Cache）。 */
static ULONG FspRingPullBatchForWorker(FSP_RING_SESSION *Session, FSP_RING_QUEUE *Queue)
{
    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
        0 != ReadAcquire(&Session->Faulted))
        return 0;

    LONG pendingSnap = ReadAcquire(&Session->PendingCount);
    if (pendingSnap <= 0)
        return 0;

    /* 1. 快照本工作线程可用资源下界（唯一消费方为本工作线程，其他线程只会归还不会减少） */
    KIRQL Irql;
    UINT32 availInflight, availSmall, availLarge, availAux, availSq;

    KeAcquireSpinLock(&Queue->PoolLock, &Irql);
    availInflight = Queue->FreeInflightTop;
    availSmall = Queue->FreeSmallTop;
    availLarge = Queue->FreeLargeTop;
    availAux = Queue->FreeAuxTop;
    KeReleaseSpinLock(&Queue->PoolLock, Irql);

    KeAcquireSpinLock(&Queue->SqLock, &Irql);
    UINT32 rawSqHead = (UINT32)ReadAcquire(&Queue->Header->SqHead);
    UINT32 sqHeadDelta = rawSqHead - Queue->LastSeenSqHead;
    UINT32 maxSqHeadDelta = Queue->LocalSqTail - Queue->LastSeenSqHead;
    if (sqHeadDelta <= maxSqHeadDelta)
    {
        Queue->LastSeenSqHead = rawSqHead;
    }
    else
    {
        InterlockedIncrement64(&Queue->InvalidCqeDropped);
        FspRingEnterFaulted(Session);
        KeReleaseSpinLock(&Queue->SqLock, Irql);
        return 0;
    }
    UINT32 sqUsed = Queue->LocalSqTail - Queue->LastSeenSqHead;
    availSq = (sqUsed < Session->SqCapacity) ? (Session->SqCapacity - sqUsed) : 0U;
    KeReleaseSpinLock(&Queue->SqLock, Irql);

    UINT32 maxCap = (availInflight < availSq) ? availInflight : availSq;
    if (0 == maxCap)
    {
        InterlockedIncrement64(&Queue->SlotExhausted);
        return 0;
    }

    /* 2. 计算公平自适应批大小：大块 (>64 KiB) 固定单条确保 4 核并行；小中块按 (Pending+Active-1)/Active 均分 */
    LONG activeSnap = ReadAcquire(&Session->ActiveWorkers);
    UINT32 div = (activeSnap > 0) ? (UINT32)activeSnap : 1U;
    UINT32 batchLimit = ((UINT32)pendingSnap + div - 1U) / div;
    if (batchLimit < 1U)
        batchLimit = 1U;
    if (batchLimit > Session->MaxPullBatch)
        batchLimit = Session->MaxPullBatch;
    if (batchLimit > maxCap)
        batchLimit = maxCap;

    PIRP PulledIrps[FSP_RING_MAX_PULL_BATCH];
    UINT32 PulledCount = 0;

    for (UINT32 i = 0; i < batchLimit; i++)
    {
        FSP_RING_PEEK_FILTER Filter;
        Filter.AllowSmall = (availSmall > 0);
        /* 仅在批首条允许拉取 LargeSlot，拉到大块立即结束本批以让其他核并行消费下一条 1 MiB */
        Filter.AllowLarge = (0 == i && availLarge > 0);
        Filter.AllowAux = (availAux > 0);
        Filter.SawIneligible = FALSE;

        PIRP Irp = IoCsqRemoveNextIrp(&Session->PendingCsq, &Filter);
        if (0 == Irp)
        {
            if (Filter.SawIneligible)
                InterlockedIncrement64(&Queue->SlotExhausted);
            break;
        }

        UINT32 slotKind = FspRingGetIrpSlotKind(Irp);
        PulledIrps[PulledCount++] = Irp;

        if (FSP_RING_SLOT_KIND_SMALL == slotKind)
        {
            if (availSmall > 0)
                availSmall--;
            if (0 == availSmall && (i + 1U) < batchLimit && ReadAcquire(&Session->PendingCount) > 0)
            {
                InterlockedIncrement64(&Queue->SlotExhausted);
                break;
            }
        }
        else if (FSP_RING_SLOT_KIND_LARGE == slotKind)
        {
            if (availLarge > 0)
                availLarge--;
            if (0 == availLarge && ReadAcquire(&Session->PendingCount) > 0)
                InterlockedIncrement64(&Queue->SlotExhausted);
            break;
        }
        else if (FSP_RING_SLOT_KIND_AUX == slotKind)
        {
            if (availAux > 0)
                availAux--;
        }
    }

    if (0 == PulledCount)
        return 0;

    /* 3. 级联唤醒：若本批拉完后共享队列仍有剩余 IRP 且还有空闲工作线程，按 LIFO 唤醒 1 名同伴并行消化 */
    if (ReadAcquire(&Session->PendingCount) > 0 && ReadAcquire(&Session->IdleTop) > 0)
    {
        UINT32 WakeOther = FSP_RING_QUEUE_ALL;
        KeAcquireSpinLock(&Session->PendingLock, &Irql);
        if (Session->PendingCount > 0 && Session->IdleTop > 0 &&
            FSP_RING_STATE_ACTIVE == ReadAcquire(&Session->State))
        {
            LONG idx = InterlockedDecrement(&Session->IdleTop);
            WakeOther = Session->IdleStack[idx];
            Session->WorkerIsIdle[WakeOther] = FALSE;
            InterlockedIncrement(&Session->ActiveWorkers);
        }
        KeReleaseSpinLock(&Session->PendingLock, Irql);

        if (FSP_RING_QUEUE_ALL != WakeOther)
        {
            InterlockedIncrement64(&Session->Queues[WakeOther].UserWakeupsSignaled);
            KeSetEvent(&Session->Queues[WakeOther].WakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }

    /* 4. 在无锁 PASSIVE_LEVEL 逐条预留私有槽、拷贝写/目录载荷并构造栈上 128 B SQE（<= 1 KiB 栈） */
    FSP_RING_SQE LocalSqes[FSP_RING_MAX_PULL_BATCH];
    FSP_RING_INFLIGHT_ENTRY *PreparedEntries[FSP_RING_MAX_PULL_BATCH];
    PIRP PreparedIrps[FSP_RING_MAX_PULL_BATCH];
    UINT32 PreparedCount = 0;
    PIRP SavedTopLevelIrp = IoGetTopLevelIrp();

    for (UINT32 k = 0; k < PulledCount; k++)
    {
        PIRP Irp = PulledIrps[k];
        FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
        UINT32 Kind = (0 != Request) ? Request->Kind : 0U;
        UINT32 Length = 0;

        if (FspFsctlTransactReadKind == Kind)
            Length = Request->Req.Read.Length;
        else if (FspFsctlTransactWriteKind == Kind)
            Length = Request->Req.Write.Length;
        else if (FspFsctlTransactQueryDirectoryKind == Kind)
            Length = Request->Req.QueryDirectory.Length;

        if (0 == Request || Irp->Cancel ||
            FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
            0 != ReadAcquire(&Session->Faulted))
        {
            FspRingFinishCanceledPendingIrpPassive(Session, Queue, Irp);
            continue;
        }

        FSP_RING_INFLIGHT_ENTRY *Entry = 0;
        BOOLEAN UsedPreCopy = FALSE;
        UINT32 PreSlotKind = 0, PreOwnerQ = 0, PreSlotId = 0;

        if (FspFsctlTransactWriteKind == Kind &&
            FspRingUnpackPreCopyTag(FspIopRequestContext(Request, FspIopRequestExtraContext),
                &PreSlotKind, &PreOwnerQ, &PreSlotId))
        {
            if (FspRingReserveEntryForPreCopied(Session, Queue, Kind, Length,
                PreSlotKind, PreOwnerQ, PreSlotId, &Entry))
            {
                /* 槽所有权已安全移交至 Inflight Entry，清零 Request 上暂存标签 */
                FspIopRequestContext(Request, FspIopRequestExtraContext) = 0;
                UsedPreCopy = TRUE;
            }
            else
            {
                /* Inflight 不足：保留 PreCopy 标签及原 SessionRef/InFlightAll 重插回 PendingCsq，失败则收尾取消 */
                InterlockedIncrement64(&Queue->SlotExhausted);
                FSP_RING_INSERT_CTX ReCtx = { FSP_RING_QUEUE_ALL, TRUE };
                if (!NT_SUCCESS(IoCsqInsertIrpEx(&Session->PendingCsq, Irp, 0, &ReCtx)))
                {
                    FspRingFinishCanceledPendingIrpPassive(Session, Queue, Irp);
                }
                else if (FSP_RING_QUEUE_ALL != ReCtx.WakeWorkerId)
                {
                    InterlockedIncrement64(&Session->Queues[ReCtx.WakeWorkerId].UserWakeupsSignaled);
                    KeSetEvent(&Session->Queues[ReCtx.WakeWorkerId].WakeEvent, IO_NO_INCREMENT, FALSE);
                }
                continue;
            }
        }
        else if (!FspRingReserveEntryAndSlot(Session, Queue, Kind, Length, &Entry))
        {
            InterlockedIncrement64(&Queue->SlotExhausted);
            FSP_RING_INSERT_CTX ReCtx = { FSP_RING_QUEUE_ALL, TRUE };
            if (!NT_SUCCESS(IoCsqInsertIrpEx(&Session->PendingCsq, Irp, 0, &ReCtx)))
            {
                FspRingFinishCanceledPendingIrpPassive(Session, Queue, Irp);
            }
            else if (FSP_RING_QUEUE_ALL != ReCtx.WakeWorkerId)
            {
                InterlockedIncrement64(&Session->Queues[ReCtx.WakeWorkerId].UserWakeupsSignaled);
                KeSetEvent(&Session->Queues[ReCtx.WakeWorkerId].WakeEvent, IO_NO_INCREMENT, FALSE);
            }
            continue;
        }

        if (FspFsctlTransactWriteKind == Kind && 0 < Length && !UsedPreCopy)
        {
            if (Irp->Cancel)
            {
                FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
                FspRingReleaseEntryAndSlot(Session, Queue, Entry);
                InterlockedIncrement64(&Queue->RingCancelled);
                InterlockedDecrement(&Ext->RingInFlightAll);
                FspIopCompleteCanceledIrp(Irp);
                FspRingSessionRelease(Session);
                continue;
            }
            PVOID SystemAddress = (0 != Irp->MdlAddress) ?
                MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute) : 0;
            if (0 == SystemAddress)
            {
                FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
                FspRingReleaseEntryAndSlot(Session, Queue, Entry);
                InterlockedDecrement(&Ext->RingInFlightAll);
                FsRtlEnterFileSystem();
                IoSetTopLevelIrp(Irp);
                FspIopCompleteIrp(Irp, STATUS_INSUFFICIENT_RESOURCES);
                IoSetTopLevelIrp(SavedTopLevelIrp);
                FsRtlExitFileSystem();
                FspRingSessionRelease(Session);
                continue;
            }
            RtlCopyMemory((PUINT8)Session->KernelViewBase + Entry->DataOffset, SystemAddress, Length);
        }

        PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
        FSP_RING_SQE *LocalSqe = &LocalSqes[PreparedCount];
        RtlZeroMemory(LocalSqe, sizeof(*LocalSqe));
        LocalSqe->RequestId = Entry->RequestId;
        LocalSqe->Kind = Kind;
        LocalSqe->CallerPid = IoGetRequestorProcessId(Irp);
        LocalSqe->IoPriorityHint = (UINT8)IoGetIoPriorityHint(Irp);
        if (BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
            LocalSqe->Flags |= FSP_RING_SQE_FLAG_PAGING_IO;
        if (0 == FspIrpTopFlags(Irp))
            LocalSqe->Flags |= FSP_RING_SQE_FLAG_TOP_LEVEL;
        if (BooleanFlagOn(IrpSp->Flags, SL_WRITE_THROUGH) ||
            (0 != IrpSp->FileObject && BooleanFlagOn(IrpSp->FileObject->Flags, FO_WRITE_THROUGH)))
            LocalSqe->Flags |= FSP_RING_SQE_FLAG_WRITE_THROUGH;

        if (FspFsctlTransactReadKind == Kind)
        {
            LocalSqe->UserContext = Request->Req.Read.UserContext;
            LocalSqe->UserContext2 = Request->Req.Read.UserContext2;
            LocalSqe->Op.Read.Offset = Request->Req.Read.Offset;
            LocalSqe->Op.Read.Length = Length;
            LocalSqe->Op.Read.Key = Request->Req.Read.Key;
            LocalSqe->Op.Read.DataSlotId = Entry->DataSlotId;
            LocalSqe->Op.Read.DataSlotKind = Entry->DataSlotKind;
            LocalSqe->Op.Read.DataOffset = Entry->DataOffset;
        }
        else if (FspFsctlTransactWriteKind == Kind)
        {
            LocalSqe->UserContext = Request->Req.Write.UserContext;
            LocalSqe->UserContext2 = Request->Req.Write.UserContext2;
            LocalSqe->Op.Write.Offset = Request->Req.Write.Offset;
            LocalSqe->Op.Write.Length = Length;
            LocalSqe->Op.Write.Key = Request->Req.Write.Key;
            LocalSqe->Op.Write.DataSlotId = Entry->DataSlotId;
            LocalSqe->Op.Write.DataSlotKind = Entry->DataSlotKind;
            LocalSqe->Op.Write.DataOffset = Entry->DataOffset;
            LocalSqe->Op.Write.ConstrainedIo = Request->Req.Write.ConstrainedIo;
            if ((UINT64)-1LL == Request->Req.Write.Offset)
                LocalSqe->Flags |= FSP_RING_SQE_FLAG_WRITE_EOF;
            if (Request->Req.Write.ConstrainedIo)
                LocalSqe->Flags |= FSP_RING_SQE_FLAG_CONSTRAINED;
            if (0 != ((UINT_PTR)FspIopRequestContext(Request, 0) & FSP_WRITE_CONTEXT_SHARED_FLAG))
                LocalSqe->Flags |= FSP_RING_SQE_FLAG_CONCURRENT_WRITE;
        }
        else if (FspFsctlTransactQueryInformationKind == Kind)
        {
            LocalSqe->UserContext = Request->Req.QueryInformation.UserContext;
            LocalSqe->UserContext2 = Request->Req.QueryInformation.UserContext2;
        }
        else if (FspFsctlTransactFlushBuffersKind == Kind)
        {
            LocalSqe->UserContext = Request->Req.FlushBuffers.UserContext;
            LocalSqe->UserContext2 = Request->Req.FlushBuffers.UserContext2;
        }
        else if (FspFsctlTransactSetInformationKind == Kind)
        {
            LocalSqe->UserContext = Request->Req.SetInformation.UserContext;
            LocalSqe->UserContext2 = Request->Req.SetInformation.UserContext2;
            LocalSqe->Op.SetInformation.FileInformationClass =
                Request->Req.SetInformation.FileInformationClass;
            if (FileBasicInformation == Request->Req.SetInformation.FileInformationClass)
            {
                LocalSqe->Op.SetInformation.FileAttributes =
                    Request->Req.SetInformation.Info.Basic.FileAttributes;
                LocalSqe->Op.SetInformation.CreationTime =
                    Request->Req.SetInformation.Info.Basic.CreationTime;
                LocalSqe->Op.SetInformation.LastAccessTime =
                    Request->Req.SetInformation.Info.Basic.LastAccessTime;
                LocalSqe->Op.SetInformation.LastWriteTime =
                    Request->Req.SetInformation.Info.Basic.LastWriteTime;
                LocalSqe->Op.SetInformation.ChangeTime =
                    Request->Req.SetInformation.Info.Basic.ChangeTime;
            }
            else if (FileAllocationInformation == Request->Req.SetInformation.FileInformationClass)
            {
                LocalSqe->Op.SetInformation.SizeOrAllocation =
                    Request->Req.SetInformation.Info.Allocation.AllocationSize;
            }
            else if (FileEndOfFileInformation == Request->Req.SetInformation.FileInformationClass)
            {
                LocalSqe->Op.SetInformation.SizeOrAllocation =
                    Request->Req.SetInformation.Info.EndOfFile.FileSize;
            }
        }
        else if (FspFsctlTransactQueryDirectoryKind == Kind)
        {
            PUINT8 AuxBase = (PUINT8)Session->KernelViewBase + Entry->DataOffset;
            UINT32 PatSize = Request->Req.QueryDirectory.Pattern.Size;
            UINT32 MrkSize = Request->Req.QueryDirectory.Marker.Size;

            LocalSqe->UserContext = Request->Req.QueryDirectory.UserContext;
            LocalSqe->UserContext2 = Request->Req.QueryDirectory.UserContext2;
            LocalSqe->Op.QueryDirectory.AuxOffset = Entry->DataOffset;
            LocalSqe->Op.QueryDirectory.AuxLength = FSP_RING_AUX_SLOT_SIZE;
            LocalSqe->Op.QueryDirectory.OutputOffset = FSP_RING_AUX_OUTPUT_OFFSET;
            LocalSqe->Op.QueryDirectory.OutputLength = Length;
            LocalSqe->Op.QueryDirectory.PatternOffset = FSP_RING_AUX_PATTERN_OFFSET;
            LocalSqe->Op.QueryDirectory.PatternLength = PatSize;
            LocalSqe->Op.QueryDirectory.MarkerOffset = FSP_RING_AUX_MARKER_OFFSET;
            LocalSqe->Op.QueryDirectory.MarkerLength = MrkSize;
            LocalSqe->Op.QueryDirectory.DataSlotId = Entry->DataSlotId;
            if (Request->Req.QueryDirectory.CaseSensitive)
                LocalSqe->Op.QueryDirectory.QueryFlags |= FSP_RING_QDIR_FLAG_CASE_SENSITIVE;
            if (Request->Req.QueryDirectory.PatternIsFileName)
                LocalSqe->Op.QueryDirectory.QueryFlags |= FSP_RING_QDIR_FLAG_PATTERN_FILENAME;

            if (0 < PatSize)
            {
                RtlCopyMemory(AuxBase + FSP_RING_AUX_PATTERN_OFFSET,
                    Request->Buffer + Request->Req.QueryDirectory.Pattern.Offset, PatSize);
                if (PatSize >= sizeof(WCHAR))
                    *(PWSTR)(AuxBase + FSP_RING_AUX_PATTERN_OFFSET + PatSize - sizeof(WCHAR)) = L'\0';
            }
            if (0 < MrkSize)
            {
                RtlCopyMemory(AuxBase + FSP_RING_AUX_MARKER_OFFSET,
                    Request->Buffer + Request->Req.QueryDirectory.Marker.Offset, MrkSize);
                if (MrkSize >= sizeof(WCHAR))
                    *(PWSTR)(AuxBase + FSP_RING_AUX_MARKER_OFFSET + MrkSize - sizeof(WCHAR)) = L'\0';
            }
        }

        PreparedEntries[PreparedCount] = Entry;
        PreparedIrps[PreparedCount] = Irp;
        PreparedCount++;
    }

    if (0 == PreparedCount)
        return 0;

    /* 5. 单次 SqLock 批量提交整批 SQE 与单次 WriteRelease(SqTail) */
    KeAcquireSpinLock(&Queue->SqLock, &Irql);

    BOOLEAN CanCommit = (FSP_RING_STATE_ACTIVE == ReadAcquire(&Session->State) &&
                         0 == ReadAcquire(&Session->Faulted));
    if (CanCommit)
    {
        rawSqHead = (UINT32)ReadAcquire(&Queue->Header->SqHead);
        sqHeadDelta = rawSqHead - Queue->LastSeenSqHead;
        maxSqHeadDelta = Queue->LocalSqTail - Queue->LastSeenSqHead;
        if (sqHeadDelta <= maxSqHeadDelta)
        {
            Queue->LastSeenSqHead = rawSqHead;
        }
        else
        {
            InterlockedIncrement64(&Queue->InvalidCqeDropped);
            FspRingEnterFaulted(Session);
            CanCommit = FALSE;
        }
    }

    if (CanCommit)
    {
        UINT32 curUsed = Queue->LocalSqTail - Queue->LastSeenSqHead;
        if (curUsed > Session->SqCapacity || (Session->SqCapacity - curUsed) < PreparedCount)
            CanCommit = FALSE;
    }

    if (!CanCommit)
    {
        FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
        KeReleaseSpinLock(&Queue->SqLock, Irql);
        InterlockedAdd(&Ext->RingInFlightAll, -(LONG)PreparedCount);
        for (UINT32 k = 0; k < PreparedCount; k++)
        {
            FspRingReleaseEntryAndSlot(Session, Queue, PreparedEntries[k]);
            InterlockedIncrement64(&Queue->RingCancelled);
            FspIopCompleteCanceledIrp(PreparedIrps[k]);
            FspRingSessionRelease(Session);
        }
        return 0;
    }

    UINT32 CommittedCount = 0;
    UINT32 CanceledCount = 0;
    UINT32 CommitIndices[FSP_RING_MAX_PULL_BATCH];
    FSP_RING_INFLIGHT_ENTRY *CanceledEntries[FSP_RING_MAX_PULL_BATCH];
    PIRP CanceledIrps[FSP_RING_MAX_PULL_BATCH];
    ULONG CommittedRead = 0, CommittedWrite = 0, CommittedQInfo = 0;
    ULONG CommittedFlush = 0, CommittedSetInfo = 0, CommittedQDir = 0;

    for (UINT32 k = 0; k < PreparedCount; k++)
    {
        if (PreparedIrps[k]->Cancel)
        {
            CanceledEntries[CanceledCount] = PreparedEntries[k];
            CanceledIrps[CanceledCount] = PreparedIrps[k];
            CanceledCount++;
            continue;
        }
        CommitIndices[CommittedCount++] = k;
    }

    if (0 < CommittedCount)
    {
        /* 在置为 INFLIGHT 与发布 SqTail 之前按批一次计账，彻底杜绝下溢并消除逐条跨核原子加 */
        InterlockedAdd(&Queue->ActiveInflight, (LONG)CommittedCount);
        LONG curTotal = InterlockedAdd(&Session->TotalActiveInflight, (LONG)CommittedCount);
        FspRingTrackInflightPeak(Session, curTotal);

        for (UINT32 c = 0; c < CommittedCount; c++)
        {
            UINT32 k = CommitIndices[c];
            FSP_RING_INFLIGHT_ENTRY *Entry = PreparedEntries[k];
            PIRP Irp = PreparedIrps[k];
            UINT32 sqIdx = (Queue->LocalSqTail + c) & Session->SqMask;

            Entry->Irp = Irp;
            InterlockedExchange(&Entry->StateAndGen,
                FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_INFLIGHT, Entry->Generation));
            RtlCopyMemory(&Queue->SqEntries[sqIdx], &LocalSqes[k], sizeof(FSP_RING_SQE));
            switch (LocalSqes[k].Kind)
            {
            case FspFsctlTransactReadKind: CommittedRead++; break;
            case FspFsctlTransactWriteKind: CommittedWrite++; break;
            case FspFsctlTransactQueryInformationKind: CommittedQInfo++; break;
            case FspFsctlTransactFlushBuffersKind: CommittedFlush++; break;
            case FspFsctlTransactSetInformationKind: CommittedSetInfo++; break;
            case FspFsctlTransactQueryDirectoryKind: CommittedQDir++; break;
            default: break;
            }
        }

        Queue->LocalSqTail += CommittedCount;
        WriteRelease(&Queue->PublishedSqTail, (LONG)Queue->LocalSqTail);
        WriteRelease(&Queue->Header->SqTail, (LONG)Queue->LocalSqTail);
    }

    KeReleaseSpinLock(&Queue->SqLock, Irql);

    if (0 < CanceledCount)
    {
        FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
        InterlockedAdd(&Ext->RingInFlightAll, -(LONG)CanceledCount);
        for (UINT32 c = 0; c < CanceledCount; c++)
        {
            FspRingReleaseEntryAndSlot(Session, Queue, CanceledEntries[c]);
            InterlockedIncrement64(&Queue->RingCancelled);
            FspIopCompleteCanceledIrp(CanceledIrps[c]);
            FspRingSessionRelease(Session);
        }
    }

    if (0 < CommittedCount)
    {
        /* 已安全进入 Inflight 生命周期（由 DoorbellRundown 与 CancelQueueIrps 托底），释放 PendingCsq 阶段的 Session 引用 */
        for (UINT32 c = 0; c < CommittedCount; c++)
            FspRingSessionRelease(Session);

        InterlockedAdd64(&Queue->RingRequestsRouted, (LONG64)CommittedCount);
        if (0 < CommittedRead)
            InterlockedAdd64(&Queue->ReadRequestsRouted, (LONG64)CommittedRead);
        if (0 < CommittedWrite)
            InterlockedAdd64(&Queue->WriteRequestsRouted, (LONG64)CommittedWrite);
        if (0 < CommittedQInfo)
            InterlockedAdd64(&Queue->QueryInfoRequestsRouted, (LONG64)CommittedQInfo);
        if (0 < CommittedFlush)
            InterlockedAdd64(&Queue->FlushRequestsRouted, (LONG64)CommittedFlush);
        if (0 < CommittedSetInfo)
            InterlockedAdd64(&Queue->SetInfoRequestsRouted, (LONG64)CommittedSetInfo);
        if (0 < CommittedQDir)
            InterlockedAdd64(&Queue->QueryDirRequestsRouted, (LONG64)CommittedQDir);
    }

    return CommittedCount;
}

/* ==================== 免 MDL 客户端前置预拷接口（严守 M-01：仅在无 FCB 锁客户端线程 PASSIVE_LEVEL 调用） ==================== */

BOOLEAN FspRingTryPreCopyWrite(
    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension,
    PIRP Irp,
    ULONG WriteLength,
    PVOID *PPreCopySession,
    PVOID *PPreCopyTag,
    NTSTATUS *PStatus)
{
    *PPreCopySession = 0;
    *PPreCopyTag = 0;
    *PStatus = STATUS_SUCCESS;

    if (0 == WriteLength ||
        WriteLength > FSP_RING_ZERO_MDL_MAX_SIZE ||
        UserMode != Irp->RequestorMode ||
        PASSIVE_LEVEL != KeGetCurrentIrql())
        return FALSE;

    FSP_RING_SESSION *Session = FspRingAcquirePublishRef(FsvolDeviceExtension);
    if (0 == Session)
        return FALSE;

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
        0 != ReadAcquire(&Session->Faulted))
    {
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    UINT32 OwnerQ = 0, SlotId = 0;
    UINT64 DataOffset = 0;
    if (!FspRingTryReserveDataSlotAnyQueue(
        Session, FSP_RING_SLOT_KIND_SMALL, &OwnerQ, &SlotId, &DataOffset))
    {
        ULONG CpuSlot = KeGetCurrentProcessorNumber() & 7U;
        InterlockedIncrement64(&FsvolDeviceExtension->DiagCpuSlots[CpuSlot].ZeroMdlWriteFallbacks);
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    NTSTATUS CopyStatus = STATUS_SUCCESS;
    try
    {
        ProbeForRead(Irp->UserBuffer, WriteLength, 1);
        RtlCopyMemory((PUINT8)Session->KernelViewBase + DataOffset, Irp->UserBuffer, WriteLength);
    }
    except (EXCEPTION_EXECUTE_HANDLER)
    {
        CopyStatus = GetExceptionCode();
        CopyStatus = FsRtlIsNtstatusExpected(CopyStatus) ? STATUS_INVALID_USER_BUFFER : CopyStatus;
    }

    if (!NT_SUCCESS(CopyStatus))
    {
        FspRingReturnDataSlot(Session, OwnerQ, FSP_RING_SLOT_KIND_SMALL, SlotId);
        FspRingReleasePublishRef(FsvolDeviceExtension);
        *PStatus = CopyStatus;
        return FALSE;
    }

    ULONG CpuSlot = KeGetCurrentProcessorNumber() & 7U;
    InterlockedIncrement64(&FsvolDeviceExtension->DiagCpuSlots[CpuSlot].ZeroMdlWriteHits);
    /* 持 SessionRefCount 交由 write.c 在后续获锁/投递期间托底 Session->Queues 生命周期，绝不跨 FCB 锁持有 PublishRundown */
    FspRingSessionAddRef(Session);
    FspRingReleasePublishRef(FsvolDeviceExtension);

    *PPreCopySession = Session;
    *PPreCopyTag = FspRingPackPreCopyTag(FSP_RING_SLOT_KIND_SMALL, OwnerQ, SlotId);
    return TRUE;
}

VOID FspRingAbortPreCopyWrite(
    PVOID PreCopySession,
    PVOID PreCopyTag)
{
    FSP_RING_SESSION *Session = (FSP_RING_SESSION *)PreCopySession;
    if (0 == Session)
        return;

    UINT32 SlotKind = 0, OwnerQ = 0, SlotId = 0;
    if (FspRingUnpackPreCopyTag(PreCopyTag, &SlotKind, &OwnerQ, &SlotId))
        FspRingReturnDataSlot(Session, OwnerQ, SlotKind, SlotId);

    FspRingSessionRelease(Session);
}

BOOLEAN FspRingTryPostPreCopiedWriteIrp(
    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension,
    PIRP Irp,
    PVOID PreCopySession,
    NTSTATUS *PResult)
{
    FSP_RING_SESSION *TargetSession = (FSP_RING_SESSION *)PreCopySession;
    if (0 == TargetSession)
        return FALSE;

    FSP_RING_SESSION *CurSession = FspRingAcquirePublishRef(FsvolDeviceExtension);
    if (CurSession != TargetSession ||
        FSP_RING_STATE_ACTIVE != ReadAcquire(&CurSession->State) ||
        0 != ReadAcquire(&CurSession->Faulted))
    {
        if (0 != CurSession)
            FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    FspIrpTimestamp(Irp) = FSP_RING_SLOT_KIND_PRECOPIED;

    FSP_RING_INSERT_CTX InsertCtx = { FSP_RING_QUEUE_ALL, FALSE };
    NTSTATUS Status = IoCsqInsertIrpEx(&CurSession->PendingCsq, Irp, 0, &InsertCtx);
    if (NT_SUCCESS(Status))
    {
        if (FSP_RING_QUEUE_ALL != InsertCtx.WakeWorkerId)
        {
            InterlockedIncrement64(&CurSession->Queues[InsertCtx.WakeWorkerId].UserWakeupsSignaled);
            KeSetEvent(&CurSession->Queues[InsertCtx.WakeWorkerId].WakeEvent, IO_NO_INCREMENT, FALSE);
        }
        if (0 != PResult)
            *PResult = STATUS_PENDING;
        FspRingReleasePublishRef(FsvolDeviceExtension);
        /* IRP 已在 PendingCsq 持有独立 SessionRefCount，释放 PreCopy 临时引用 */
        FspRingSessionRelease(TargetSession);
        return TRUE;
    }

    FspRingReleasePublishRef(FsvolDeviceExtension);
    return FALSE;
}

/* ==================== 热路径切入点（由 driver.h & dirctl.c 调用） ==================== */

BOOLEAN FspRingTryPostIrp(
    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension,
    PIRP Irp,
    BOOLEAN BestEffort,
    NTSTATUS *PResult)
{
    UNREFERENCED_PARAMETER(BestEffort);

    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
    FSP_RING_SESSION *Session = FspRingAcquirePublishRef(FsvolDeviceExtension);
    if (0 == Session)
        return FALSE;

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
    {
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    BOOLEAN Eligible = FALSE;
    UINT32 SlotKind = FSP_RING_SLOT_KIND_NONE;
    if (0 != Request)
    {
        switch (Request->Kind)
        {
        case FspFsctlTransactReadKind:
            if (Request->Req.Read.Length <= FSP_RING_MAX_PAYLOAD_SIZE &&
                (0 == Request->Req.Read.Length || 0 != Irp->MdlAddress))
            {
                Eligible = TRUE;
                if (0 < Request->Req.Read.Length)
                    SlotKind = (Request->Req.Read.Length <= FSP_RING_SMALL_SLOT_SIZE) ?
                        FSP_RING_SLOT_KIND_SMALL : FSP_RING_SLOT_KIND_LARGE;
            }
            break;
        case FspFsctlTransactWriteKind:
            if (Request->Req.Write.Length <= FSP_RING_MAX_PAYLOAD_SIZE &&
                (0 == Request->Req.Write.Length || 0 != Irp->MdlAddress))
            {
                Eligible = TRUE;
                if (0 < Request->Req.Write.Length)
                    SlotKind = (Request->Req.Write.Length <= FSP_RING_SMALL_SLOT_SIZE) ?
                        FSP_RING_SLOT_KIND_SMALL : FSP_RING_SLOT_KIND_LARGE;
            }
            break;
        case FspFsctlTransactQueryInformationKind:
        case FspFsctlTransactFlushBuffersKind:
            Eligible = TRUE;
            SlotKind = FSP_RING_SLOT_KIND_NONE;
            break;
        case FspFsctlTransactSetInformationKind:
            if (FileBasicInformation == Request->Req.SetInformation.FileInformationClass ||
                FileAllocationInformation == Request->Req.SetInformation.FileInformationClass ||
                FileEndOfFileInformation == Request->Req.SetInformation.FileInformationClass)
            {
                Eligible = TRUE;
                SlotKind = FSP_RING_SLOT_KIND_NONE;
            }
            break;
        case FspFsctlTransactQueryDirectoryKind:
            if (0 != Irp->MdlAddress &&
                Request->Req.QueryDirectory.Length <= FSP_RING_AUX_OUTPUT_CAPACITY &&
                Request->Req.QueryDirectory.Pattern.Size <= FSP_RING_AUX_PATTERN_CAPACITY &&
                Request->Req.QueryDirectory.Marker.Size <= FSP_RING_AUX_MARKER_CAPACITY)
            {
                Eligible = TRUE;
                SlotKind = FSP_RING_SLOT_KIND_AUX;
            }
            break;
        default:
            break;
        }
    }

    if (!Eligible)
    {
        InterlockedIncrement64(&Session->FallbackCount);
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    FspIrpTimestamp(Irp) = SlotKind;

    FSP_RING_INSERT_CTX InsertCtx = { FSP_RING_QUEUE_ALL, FALSE };
    NTSTATUS Status = IoCsqInsertIrpEx(&Session->PendingCsq, Irp, 0, &InsertCtx);
    if (NT_SUCCESS(Status))
    {
        if (FSP_RING_QUEUE_ALL != InsertCtx.WakeWorkerId)
        {
            InterlockedIncrement64(&Session->Queues[InsertCtx.WakeWorkerId].UserWakeupsSignaled);
            KeSetEvent(&Session->Queues[InsertCtx.WakeWorkerId].WakeEvent, IO_NO_INCREMENT, FALSE);
        }
        if (0 != PResult)
            *PResult = STATUS_PENDING;
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return TRUE;
    }

    FspRingReleasePublishRef(FsvolDeviceExtension);
    return FALSE;
}

/* ==================== CQ 同步内联完成分发 (RING-01 / RING-02) ==================== */

static VOID FspRingCompleteReadIrp(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    PIRP Irp,
    FSP_RING_INFLIGHT_ENTRY *Entry,
    const FSP_RING_CQE *LocalCqe)
{
    NTSTATUS Status = (NTSTATUS)LocalCqe->IoStatus.Status;

    if (STATUS_PENDING == Status ||
        FlagOn(Status, FSP_STATUS_PRIVATE_BIT | FSP_STATUS_IGNORE_BIT))
        Status = STATUS_INTERNAL_ERROR;

    if (!NT_SUCCESS(Status))
    {
        Irp->IoStatus.Information = 0;
        FspIopCompleteIrp(Irp, Status);
        return;
    }

    UINT32 Bytes = LocalCqe->BytesTransferred;
    if (Bytes > Entry->ExpectedLength || Bytes != LocalCqe->IoStatus.Information)
    {
        InterlockedIncrement64(&Queue->InvalidCqeDropped);
        Irp->IoStatus.Information = 0;
        FspIopCompleteIrp(Irp, STATUS_INTERNAL_ERROR);
        return;
    }

    if (0 < Bytes)
    {
        PVOID SystemAddress = MmGetSystemAddressForMdlSafe(
            Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
        if (0 == SystemAddress)
        {
            Irp->IoStatus.Information = 0;
            FspIopCompleteIrp(Irp, STATUS_INSUFFICIENT_RESOURCES);
            return;
        }
        RtlCopyMemory(SystemAddress, (PUINT8)Session->KernelViewBase + Entry->DataOffset, Bytes);
    }

    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    LARGE_INTEGER ReadOffset = IrpSp->Parameters.Read.ByteOffset;
    BOOLEAN PagingIo = BooleanFlagOn(Irp->Flags, IRP_PAGING_IO);
    BOOLEAN SynchronousIo = BooleanFlagOn(FileObject->Flags, FO_SYNCHRONOUS_IO);
    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);

    if (0 == FspIrpTopFlags(Irp))
    {
        if (SynchronousIo && !PagingIo)
            FileObject->CurrentByteOffset.QuadPart = ReadOffset.QuadPart + Bytes;
        FspIopResetRequest(Request, 0);
    }
    else
    {
        ASSERT(PagingIo);
        FspIopResetRequest(Request, 0);
    }

    Irp->IoStatus.Information = Bytes;
    FspIopCompleteIrp(Irp, STATUS_SUCCESS);
}

/* 直通写完成路径：与 src\sys\write.c:648-695 完全等价，消除 LocalRsp 栈清零、二次拷贝与 FspIopDispatchComplete 间接分发 */
static VOID FspRingCompleteWriteIrp(
    FSP_RING_QUEUE *Queue,
    PIRP Irp,
    FSP_RING_INFLIGHT_ENTRY *Entry,
    const FSP_RING_CQE *LocalCqe)
{
    NTSTATUS Status = (NTSTATUS)LocalCqe->IoStatus.Status;

    if (STATUS_PENDING == Status ||
        FlagOn(Status, FSP_STATUS_PRIVATE_BIT | FSP_STATUS_IGNORE_BIT))
        Status = STATUS_INTERNAL_ERROR;

    if (!NT_SUCCESS(Status))
    {
        Irp->IoStatus.Information = 0;
        FspIopCompleteIrp(Irp, Status);
        return;
    }

    UINT32 Bytes = LocalCqe->BytesTransferred;
    if (0 == (LocalCqe->Flags & FSP_RING_CQE_FLAG_HAS_FILE_INFO) ||
        Bytes > Entry->ExpectedLength ||
        Bytes != LocalCqe->IoStatus.Information)
    {
        InterlockedIncrement64(&Queue->InvalidCqeDropped);
        Irp->IoStatus.Information = 0;
        FspIopCompleteIrp(Irp, STATUS_INTERNAL_ERROR);
        return;
    }

    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    LARGE_INTEGER WriteOffset = IrpSp->Parameters.Write.ByteOffset;
    BOOLEAN WriteToEndOfFile =
        FILE_WRITE_TO_END_OF_FILE == WriteOffset.LowPart && -1L == WriteOffset.HighPart;
    BOOLEAN PagingIo = BooleanFlagOn(Irp->Flags, IRP_PAGING_IO);
    BOOLEAN SynchronousIo = BooleanFlagOn(FileObject->Flags, FO_SYNCHRONOUS_IO);
    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);

    if (0 == FspIrpTopFlags(Irp))
    {
        BOOLEAN SharedLock = 0 !=
            ((UINT_PTR)FspIopRequestContext(Request, 0) & FSP_WRITE_CONTEXT_SHARED_FLAG);

        if (SharedLock)
        {
            FspFileNodeUpdateSharedWriteFileInfo(FileNode, &LocalCqe->Op.Write.FileInfo);
        }
        else
        {
            UINT64 OriginalFileSize = FileNode->Header.FileSize.QuadPart;

            FspFileNodeSetFileInfo(FileNode, FileObject, &LocalCqe->Op.Write.FileInfo, TRUE);

            if (OriginalFileSize != LocalCqe->Op.Write.FileInfo.FileSize)
                FspFileNodeNotifyChange(FileNode, FILE_NOTIFY_CHANGE_SIZE, FILE_ACTION_MODIFIED, FALSE);
        }

        if (SynchronousIo && !PagingIo)
            FileObject->CurrentByteOffset.QuadPart = WriteToEndOfFile ?
                LocalCqe->Op.Write.FileInfo.FileSize :
                WriteOffset.QuadPart + Bytes;

        if (!PagingIo && !FlagOn(FileObject->Flags, FO_FILE_MODIFIED))
            InterlockedOr((volatile LONG *)&FileObject->Flags, FO_FILE_MODIFIED);

        FspIopResetRequest(Request, 0);
    }
    else
    {
        ASSERT(PagingIo);
        FspIopResetRequest(Request, 0);
    }

    Irp->IoStatus.Information = Bytes;
    FspIopCompleteIrp(Irp, STATUS_SUCCESS);
}

static VOID FspRingCompleteQueryInfoIrp(
    FSP_RING_QUEUE *Queue,
    PIRP Irp,
    FSP_RING_INFLIGHT_ENTRY *Entry,
    const FSP_RING_CQE *LocalCqe)
{
    UINT8 LocalRspBytes[sizeof(FSP_FSCTL_TRANSACT_RSP)];
    FSP_FSCTL_TRANSACT_RSP *LocalRsp = (FSP_FSCTL_TRANSACT_RSP *)LocalRspBytes;
    NTSTATUS Status = (NTSTATUS)LocalCqe->IoStatus.Status;

    if (STATUS_PENDING == Status ||
        FlagOn(Status, FSP_STATUS_PRIVATE_BIT | FSP_STATUS_IGNORE_BIT))
        Status = STATUS_INTERNAL_ERROR;

    if (NT_SUCCESS(Status))
    {
        if (0 == (LocalCqe->Flags & FSP_RING_CQE_FLAG_HAS_FILE_INFO) ||
            0 != LocalCqe->BytesTransferred ||
            0 != LocalCqe->IoStatus.Information)
        {
            InterlockedIncrement64(&Queue->InvalidCqeDropped);
            Status = STATUS_INTERNAL_ERROR;
        }
    }

    RtlZeroMemory(LocalRspBytes, sizeof(LocalRspBytes));
    LocalRsp->Version = 0;
    LocalRsp->Size = (UINT16)sizeof(FSP_FSCTL_TRANSACT_RSP);
    LocalRsp->Kind = Entry->ExpectedKind;
    LocalRsp->Hint = (UINT64)(UINT_PTR)Irp;
    LocalRsp->IoStatus.Status = (UINT32)Status;
    LocalRsp->IoStatus.Information = 0;

    if (NT_SUCCESS(Status))
    {
        RtlCopyMemory(&LocalRsp->Rsp.QueryInformation.FileInfo,
            &LocalCqe->Op.QueryInformation.FileInfo, sizeof(FSP_FSCTL_FILE_INFO));
    }

    FspIopDispatchComplete(Irp, LocalRsp);
}

static VOID FspRingCompleteFlushIrp(
    FSP_RING_QUEUE *Queue,
    PIRP Irp,
    FSP_RING_INFLIGHT_ENTRY *Entry,
    const FSP_RING_CQE *LocalCqe)
{
    UINT8 LocalRspBytes[sizeof(FSP_FSCTL_TRANSACT_RSP)];
    FSP_FSCTL_TRANSACT_RSP *LocalRsp = (FSP_FSCTL_TRANSACT_RSP *)LocalRspBytes;
    NTSTATUS Status = (NTSTATUS)LocalCqe->IoStatus.Status;

    if (STATUS_PENDING == Status ||
        FlagOn(Status, FSP_STATUS_PRIVATE_BIT | FSP_STATUS_IGNORE_BIT))
        Status = STATUS_INTERNAL_ERROR;

    if (NT_SUCCESS(Status) &&
        (0 != LocalCqe->BytesTransferred || 0 != LocalCqe->IoStatus.Information))
    {
        InterlockedIncrement64(&Queue->InvalidCqeDropped);
        Status = STATUS_INTERNAL_ERROR;
    }

    RtlZeroMemory(LocalRspBytes, sizeof(LocalRspBytes));
    LocalRsp->Version = 0;
    LocalRsp->Size = (UINT16)sizeof(FSP_FSCTL_TRANSACT_RSP);
    LocalRsp->Kind = Entry->ExpectedKind;
    LocalRsp->Hint = (UINT64)(UINT_PTR)Irp;
    LocalRsp->IoStatus.Status = (UINT32)Status;
    LocalRsp->IoStatus.Information = 0;

    if (NT_SUCCESS(Status) && 0 != (LocalCqe->Flags & FSP_RING_CQE_FLAG_HAS_FILE_INFO))
    {
        RtlCopyMemory(&LocalRsp->Rsp.FlushBuffers.FileInfo,
            &LocalCqe->Op.FlushBuffers.FileInfo, sizeof(FSP_FSCTL_FILE_INFO));
    }

    FspIopDispatchComplete(Irp, LocalRsp);
}

static VOID FspRingCompleteSetInfoIrp(
    FSP_RING_QUEUE *Queue,
    PIRP Irp,
    FSP_RING_INFLIGHT_ENTRY *Entry,
    const FSP_RING_CQE *LocalCqe)
{
    UINT8 LocalRspBytes[sizeof(FSP_FSCTL_TRANSACT_RSP)];
    FSP_FSCTL_TRANSACT_RSP *LocalRsp = (FSP_FSCTL_TRANSACT_RSP *)LocalRspBytes;
    NTSTATUS Status = (NTSTATUS)LocalCqe->IoStatus.Status;

    if (STATUS_PENDING == Status ||
        FlagOn(Status, FSP_STATUS_PRIVATE_BIT | FSP_STATUS_IGNORE_BIT))
        Status = STATUS_INTERNAL_ERROR;

    if (NT_SUCCESS(Status))
    {
        if (0 == (LocalCqe->Flags & FSP_RING_CQE_FLAG_HAS_FILE_INFO) ||
            0 != LocalCqe->BytesTransferred ||
            0 != LocalCqe->IoStatus.Information)
        {
            InterlockedIncrement64(&Queue->InvalidCqeDropped);
            Status = STATUS_INTERNAL_ERROR;
        }
    }

    RtlZeroMemory(LocalRspBytes, sizeof(LocalRspBytes));
    LocalRsp->Version = 0;
    LocalRsp->Size = (UINT16)sizeof(FSP_FSCTL_TRANSACT_RSP);
    LocalRsp->Kind = Entry->ExpectedKind;
    LocalRsp->Hint = (UINT64)(UINT_PTR)Irp;
    LocalRsp->IoStatus.Status = (UINT32)Status;
    LocalRsp->IoStatus.Information = 0;

    if (NT_SUCCESS(Status))
    {
        RtlCopyMemory(&LocalRsp->Rsp.SetInformation.FileInfo,
            &LocalCqe->Op.SetInformation.FileInfo, sizeof(FSP_FSCTL_FILE_INFO));
    }

    FspIopDispatchComplete(Irp, LocalRsp);
}

/* QueryDirectory 零双读完成：先将 AuxArena 输出单次快照至内核私有 PagedPool 缓冲再解析 */
static VOID FspRingCompleteQueryDirIrp(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    PIRP Irp,
    FSP_RING_INFLIGHT_ENTRY *Entry,
    const FSP_RING_CQE *LocalCqe)
{
    NTSTATUS Status = (NTSTATUS)LocalCqe->IoStatus.Status;

    if (STATUS_PENDING == Status ||
        FlagOn(Status, FSP_STATUS_PRIVATE_BIT | FSP_STATUS_IGNORE_BIT))
        Status = STATUS_INTERNAL_ERROR;

    if (!NT_SUCCESS(Status))
    {
        FspFsvolQueryDirectoryCompleteRing(Irp, Status, 0, 0);
        return;
    }

    UINT32 Bytes = LocalCqe->BytesTransferred;
    if (Bytes > Entry->ExpectedLength ||
        Bytes > FSP_RING_AUX_OUTPUT_CAPACITY ||
        Bytes != LocalCqe->IoStatus.Information)
    {
        InterlockedIncrement64(&Queue->InvalidCqeDropped);
        FspFsvolQueryDirectoryCompleteRing(Irp, STATUS_INTERNAL_ERROR, 0, 0);
        return;
    }

    if (0 == Bytes)
    {
        FspFsvolQueryDirectoryCompleteRing(Irp, STATUS_SUCCESS, 0, 0);
        return;
    }

    PVOID Snapshot = FspAlloc(Bytes);
    if (0 == Snapshot)
    {
        FspFsvolQueryDirectoryCompleteRing(Irp, STATUS_INSUFFICIENT_RESOURCES, 0, 0);
        return;
    }

    RtlCopyMemory(Snapshot,
        (PUINT8)Session->KernelViewBase + Entry->DataOffset + FSP_RING_AUX_OUTPUT_OFFSET,
        Bytes);

    /* Snapshot 生命周期移交至 FspFsvolQueryDirectoryCompleteRing 统一释放（兼容同步、翻页重投递与异步 WorkItem） */
    FspFsvolQueryDirectoryCompleteRing(Irp, STATUS_SUCCESS, Snapshot, Bytes);
}

/* 短自旋锁批量弹出 CQ 快照至内核栈，释锁后在 PASSIVE_LEVEL 完成全部 IRP（支持跨队列真异步乱序完成） */
static ULONG FspRingDrainCqOnce(FSP_RING_SESSION *Session, FSP_RING_QUEUE *Queue)
{
    ULONG TotalProcessed = 0;
    UINT32 PreferredWakeQueue = FSP_RING_QUEUE_ALL;
    PIRP SavedTopLevelIrp = IoGetTopLevelIrp();
    BOOLEAN EnteredFs = FALSE;

    for (;;)
    {
        FSP_RING_CQE LocalBatch[FSP_RING_CQ_DRAIN_BATCH];
        UINT32 BatchCount = 0;
        BOOLEAN MoreAvailable = FALSE;
        KIRQL Irql;

        KeAcquireSpinLock(&Queue->CqLock, &Irql);

        UINT32 rawCqTail = (UINT32)ReadAcquire(&Queue->Header->CqTail);
        UINT32 cqHead = Queue->LocalCqHead;

        UINT32 cqDelta = rawCqTail - Queue->LastSeenCqTail;
        UINT32 alreadyUnconsumed = Queue->LastSeenCqTail - cqHead;
        UINT32 maxAdvance = (alreadyUnconsumed <= Session->CqCapacity) ?
            (Session->CqCapacity - alreadyUnconsumed) : 0U;

        if (cqDelta <= maxAdvance)
        {
            Queue->LastSeenCqTail = rawCqTail;
        }
        else
        {
            InterlockedIncrement64(&Queue->InvalidCqeDropped);
            FspRingEnterFaulted(Session);
            KeReleaseSpinLock(&Queue->CqLock, Irql);
            break;
        }

        UINT32 Available = Queue->LastSeenCqTail - cqHead;
        if (0 == Available)
        {
            KeReleaseSpinLock(&Queue->CqLock, Irql);
            break;
        }

        BatchCount = (Available > FSP_RING_CQ_DRAIN_BATCH) ? FSP_RING_CQ_DRAIN_BATCH : Available;
        MoreAvailable = (Available > BatchCount);

        for (UINT32 i = 0; i < BatchCount; i++)
        {
            UINT32 cqIdx = (cqHead + i) & Session->CqMask;
            RtlCopyMemory(&LocalBatch[i], &Queue->CqEntries[cqIdx], sizeof(FSP_RING_CQE));
        }

        cqHead += BatchCount;
        Queue->LocalCqHead = cqHead;
        WriteRelease(&Queue->Header->CqHead, (LONG)cqHead);

        KeReleaseSpinLock(&Queue->CqLock, Irql);

        if (!EnteredFs)
        {
            FsRtlEnterFileSystem();
            EnteredFs = TRUE;
        }

        struct
        {
            FSP_RING_QUEUE *OwnerQueue;
            FSP_RING_INFLIGHT_ENTRY *Entry;
            PIRP Irp;
            UINT32 CqeIdx;
        } Claimed[FSP_RING_CQ_DRAIN_BATCH];
        UINT32 ClaimedCount = 0;
        UINT32 SameQueueClaimed = 0;
        UINT32 CrossQueueClaimed = 0;

        /* Pass 1：校验并原子夺权所有有效 CQE */
        for (UINT32 i = 0; i < BatchCount; i++)
        {
            const FSP_RING_CQE *LocalCqe = &LocalBatch[i];

            if (!FspRingValidateCqeLayout(LocalCqe))
            {
                InterlockedIncrement64(&Queue->InvalidCqeDropped);
                continue;
            }

            UINT32 cqeEpoch = FspRingRequestIdEpoch(LocalCqe->RequestId);
            UINT32 cqeQueue = FspRingRequestIdQueue(LocalCqe->RequestId);
            UINT32 cqeGen = FspRingRequestIdGeneration(LocalCqe->RequestId);
            UINT32 slotIdx = FspRingRequestIdSlot(LocalCqe->RequestId);

            /* v2 真异步乱序完成：允许跨队列提交至任意活跃 CQ，但仍严格校验 Epoch / QueueId 范围 / Gen / Slot */
            if (cqeEpoch != Session->Epoch ||
                cqeQueue >= Session->QueueCount ||
                0 == cqeGen ||
                slotIdx >= Session->MaxInflight)
            {
                InterlockedIncrement64(&Queue->InvalidCqeDropped);
                continue;
            }

            FSP_RING_QUEUE *OwnerQueue = &Session->Queues[cqeQueue];
            FSP_RING_INFLIGHT_ENTRY *Entry = &OwnerQueue->Inflight[slotIdx];
            LONG expectedSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_INFLIGHT, cqeGen);
            LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, cqeGen);

            LONG prevSg = InterlockedCompareExchange(&Entry->StateAndGen, completingSg, expectedSg);
            if (prevSg != expectedSg)
            {
                LONG cancelingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING, cqeGen);
                LONG cancelingCqeSeenSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING_CQE_SEEN, cqeGen);
                LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, cqeGen);

                if (prevSg == cancelingSg || prevSg == canceledWaitSg)
                {
                    if (LocalCqe->Kind != Entry->ExpectedKind ||
                        STATUS_PENDING == (NTSTATUS)LocalCqe->IoStatus.Status)
                    {
                        InterlockedIncrement64(&Queue->InvalidCqeDropped);
                        continue;
                    }
                    if (prevSg == cancelingSg)
                    {
                        if (InterlockedCompareExchange(&Entry->StateAndGen, cancelingCqeSeenSg, cancelingSg) == cancelingSg)
                            continue;
                    }
                    if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
                    {
                        FspRingReleaseEntryAndSlot(Session, OwnerQueue, Entry);
                        PreferredWakeQueue = OwnerQueue->QueueId;
                        TotalProcessed++;
                    }
                    continue;
                }

                InterlockedIncrement64(&Queue->StaleCqeDropped);
                continue;
            }

            PIRP Irp = Entry->Irp;
            Entry->Irp = 0;

            Claimed[ClaimedCount].OwnerQueue = OwnerQueue;
            Claimed[ClaimedCount].Entry = Entry;
            Claimed[ClaimedCount].Irp = Irp;
            Claimed[ClaimedCount].CqeIdx = i;
            ClaimedCount++;
            if (OwnerQueue == Queue)
                SameQueueClaimed++;
            else
                CrossQueueClaimed++;
        }

        /* 在唤醒任何客户端线程前整批一次扣减在途计数与统一未完成计数，消除乱序写回旧值与逐条跨核原子减 */
        if (0 < ClaimedCount)
        {
            FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
            TotalProcessed += ClaimedCount;
            if (0 < SameQueueClaimed)
                InterlockedAdd(&Queue->ActiveInflight, -(LONG)SameQueueClaimed);
            if (0 < CrossQueueClaimed)
            {
                InterlockedAdd64(&Queue->CrossQueueCqeCompletions, (LONG64)CrossQueueClaimed);
                for (UINT32 c = 0; c < ClaimedCount; c++)
                {
                    if (Claimed[c].OwnerQueue != Queue)
                        InterlockedDecrement(&Claimed[c].OwnerQueue->ActiveInflight);
                }
            }
            InterlockedAdd(&Session->TotalActiveInflight, -(LONG)ClaimedCount);
            InterlockedAdd(&Ext->RingInFlightAll, -(LONG)ClaimedCount);
        }

        /* Pass 2：完成已夺权 IRP 并归还槽位 */
        ULONG SameQueueCompletions = 0;
        for (UINT32 c = 0; c < ClaimedCount; c++)
        {
            FSP_RING_QUEUE *OwnerQueue = Claimed[c].OwnerQueue;
            FSP_RING_INFLIGHT_ENTRY *Entry = Claimed[c].Entry;
            PIRP Irp = Claimed[c].Irp;
            const FSP_RING_CQE *LocalCqe = &LocalBatch[Claimed[c].CqeIdx];

            if (0 != Irp)
            {
                IoSetTopLevelIrp(Irp);
                if (LocalCqe->Kind != Entry->ExpectedKind)
                {
                    InterlockedIncrement64(&Queue->InvalidCqeDropped);
                    Irp->IoStatus.Information = 0;
                    FspIopCompleteIrp(Irp, STATUS_INTERNAL_ERROR);
                }
                else
                {
                    BOOLEAN OkKind = TRUE;
                    switch (Entry->ExpectedKind)
                    {
                    case FspFsctlTransactReadKind:
                        FspRingCompleteReadIrp(Session, Queue, Irp, Entry, LocalCqe);
                        break;
                    case FspFsctlTransactWriteKind:
                        FspRingCompleteWriteIrp(Queue, Irp, Entry, LocalCqe);
                        break;
                    case FspFsctlTransactQueryInformationKind:
                        FspRingCompleteQueryInfoIrp(Queue, Irp, Entry, LocalCqe);
                        break;
                    case FspFsctlTransactFlushBuffersKind:
                        FspRingCompleteFlushIrp(Queue, Irp, Entry, LocalCqe);
                        break;
                    case FspFsctlTransactSetInformationKind:
                        FspRingCompleteSetInfoIrp(Queue, Irp, Entry, LocalCqe);
                        break;
                    case FspFsctlTransactQueryDirectoryKind:
                        FspRingCompleteQueryDirIrp(Session, Queue, Irp, Entry, LocalCqe);
                        break;
                    default:
                        OkKind = FALSE;
                        InterlockedIncrement64(&Queue->InvalidCqeDropped);
                        Irp->IoStatus.Information = 0;
                        FspIopCompleteIrp(Irp, STATUS_INTERNAL_ERROR);
                        break;
                    }
                    if (OkKind)
                    {
                        if (OwnerQueue == Queue)
                            SameQueueCompletions++;
                        else
                            InterlockedIncrement64(&OwnerQueue->RingCompletions);
                    }
                }
                IoSetTopLevelIrp(SavedTopLevelIrp);
            }

            UINT32 ReturnedSlotOwnerQ = Entry->DataSlotOwnerQueue;
            FspRingReleaseEntryAndSlot(Session, OwnerQueue, Entry);
            PreferredWakeQueue = (ReturnedSlotOwnerQ < Session->QueueCount) ? ReturnedSlotOwnerQ : OwnerQueue->QueueId;
        }
        if (0 < SameQueueCompletions)
            InterlockedAdd64(&Queue->RingCompletions, (LONG64)SameQueueCompletions);

        if (!MoreAvailable || 0 != ReadAcquire(&Session->Faulted))
            break;
    }

    if (EnteredFs)
        FsRtlExitFileSystem();

    /* 归槽后若 PendingCsq 非空且有空闲同伴，优先唤醒刚收到归还槽位的 OwnerQueue，消除跨队列异步饥饿 */
    if (0 < TotalProcessed &&
        FSP_RING_STATE_ACTIVE == ReadAcquire(&Session->State) &&
        ReadAcquire(&Session->PendingCount) > 0 &&
        ReadAcquire(&Session->IdleTop) > 0)
    {
        KIRQL Irql;
        UINT32 WakePeer = FSP_RING_QUEUE_ALL;
        KeAcquireSpinLock(&Session->PendingLock, &Irql);
        if (Session->PendingCount > 0 && Session->IdleTop > 0 &&
            FSP_RING_STATE_ACTIVE == ReadAcquire(&Session->State))
        {
            if (FSP_RING_QUEUE_ALL != PreferredWakeQueue &&
                PreferredWakeQueue < Session->QueueCount &&
                Session->WorkerIsIdle[PreferredWakeQueue])
            {
                FspRingRemoveWorkerFromIdleLocked(Session, PreferredWakeQueue);
                WakePeer = PreferredWakeQueue;
            }
            else
            {
                LONG idx = InterlockedDecrement(&Session->IdleTop);
                WakePeer = Session->IdleStack[idx];
                Session->WorkerIsIdle[WakePeer] = FALSE;
                InterlockedIncrement(&Session->ActiveWorkers);
            }
        }
        KeReleaseSpinLock(&Session->PendingLock, Irql);
        if (FSP_RING_QUEUE_ALL != WakePeer)
        {
            InterlockedIncrement64(&Session->Queues[WakePeer].UserWakeupsSignaled);
            KeSetEvent(&Session->Queues[WakePeer].WakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }

    return TotalProcessed;
}

static ULONG FspRingDrainRetriedIoq(FSP_RING_SESSION *Session)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
    ULONG Count = FspIoqRetriedIrpCount(Ext->Ioq);
    ULONG Done = 0;
    PIRP FirstReposted = 0;

    if (0 == Count)
        return 0;

    PIRP SavedTopLevelIrp = IoGetTopLevelIrp();
    FsRtlEnterFileSystem();
    while (0 < Count--)
    {
        PIRP RetriedIrp = FspIoqNextCompleteIrp(Ext->Ioq, FirstReposted);
        if (0 == RetriedIrp)
            break;

        IoSetTopLevelIrp(RetriedIrp);
        FSP_FSCTL_TRANSACT_RSP *Rsp = FspIopIrpResponse(RetriedIrp);
        NTSTATUS Status = FspIopDispatchComplete(RetriedIrp, Rsp);
        IoSetTopLevelIrp(SavedTopLevelIrp);
        Done++;
        if (STATUS_PENDING == Status && 0 == FirstReposted)
            FirstReposted = RetriedIrp;
    }
    FsRtlExitFileSystem();
    return Done;
}

/* 取消单工作线程在途 IRP；ReclaimSlots=FALSE 时保留数据槽不提前归还（用于存活进程 FAULTED 隔离） */
static VOID FspRingCancelQueueIrps(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    BOOLEAN ReclaimSlots)
{
    KIRQL Irql;

    KeAcquireSpinLock(&Queue->SqLock, &Irql);
    KeReleaseSpinLock(&Queue->SqLock, Irql);

    if (0 == Queue->Inflight)
        return;

    for (UINT32 i = 0; i < Session->MaxInflight; i++)
    {
        FSP_RING_INFLIGHT_ENTRY *Entry = &Queue->Inflight[i];
        LONG curSg = InterlockedCompareExchange(&Entry->StateAndGen, 0, 0);
        UINT32 st = FSP_RING_GET_STATE(curSg);
        UINT32 gen = FSP_RING_GET_GEN(curSg);
        LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, gen);

        if (FSP_RING_ENTRY_INFLIGHT == st)
        {
            LONG targetSg = ReclaimSlots ? completingSg :
                FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING, gen);
            if (InterlockedCompareExchange(&Entry->StateAndGen, targetSg, curSg) != curSg)
                continue;

            FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
            PIRP Irp = Entry->Irp;
            Entry->Irp = 0;
            InterlockedDecrement(&Queue->ActiveInflight);
            InterlockedDecrement(&Session->TotalActiveInflight);
            InterlockedDecrement(&Ext->RingInFlightAll);

            if (0 != Irp)
            {
                InterlockedIncrement64(&Queue->RingCancelled);
                FspIopCompleteCanceledIrp(Irp);
            }

            if (ReclaimSlots)
            {
                FspRingReleaseEntryAndSlot(Session, Queue, Entry);
            }
            else
            {
                LONG cancelingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING, gen);
                LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, gen);
                (VOID)InterlockedCompareExchange(&Entry->StateAndGen, canceledWaitSg, cancelingSg);
            }
        }
        else if (ReclaimSlots &&
                 (FSP_RING_ENTRY_CANCELED_WAIT_CQE == st ||
                  FSP_RING_ENTRY_CANCELING == st ||
                  FSP_RING_ENTRY_CANCELING_CQE_SEEN == st))
        {
            if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, curSg) == curSg)
                FspRingReleaseEntryAndSlot(Session, Queue, Entry);
        }
    }
}

/* ==================== 异步清理工作项与轻量进程存活看门狗（热路径零唤醒） ==================== */

static VOID FspRingAsyncCleanupWork(PVOID Context)
{
    FSP_RING_SESSION *TargetSession = (FSP_RING_SESSION *)Context;
    PDEVICE_OBJECT FsvolDeviceObject = TargetSession->FsvolDeviceObject;

    FspRingVolumeDetachInternal(FsvolDeviceObject, TargetSession, TRUE, 0);

    FspRingSessionRelease(TargetSession);
    FspDeviceDereference(FsvolDeviceObject);
}

static VOID FspRingProcessWatchdogThread(PVOID Context)
{
    FSP_RING_SESSION *Session = (FSP_RING_SESSION *)Context;
    PVOID WaitObjects[3];
    WaitObjects[0] = &Session->WatchdogStopEvent;
    WaitObjects[1] = Session->OwnerProcess;
    WaitObjects[2] = &Session->FaultedEvent;
    BOOLEAN FaultHandled = FALSE;

    for (;;)
    {
        ULONG ObjCount = FaultHandled ? 2U : 3U;
        NTSTATUS WaitStatus = KeWaitForMultipleObjects(
            ObjCount, WaitObjects, WaitAny, Executive, KernelMode, FALSE, 0, 0);

        if (STATUS_WAIT_0 == WaitStatus)
            break;

        if (STATUS_WAIT_1 == WaitStatus ||
            STATUS_PENDING != PsGetProcessExitStatus(Session->OwnerProcess))
        {
            InterlockedExchange(&Session->ProcessExited, 1);
            InterlockedExchange(&Session->StopRequested, 1);
            InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
            FspRingWakeAllQueuesForStop(Session);

            FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
            FspIoqStop(Ext->Ioq, TRUE);
            FspRingQueueAsyncCleanup(Session);
            break;
        }

        if (STATUS_WAIT_2 == WaitStatus)
        {
            FaultHandled = TRUE;
            FspRingCancelPendingIrps(Session);
            if (0 != Session->Queues)
            {
                for (UINT32 q = 0; q < Session->QueueCount; q++)
                    FspRingCancelQueueIrps(Session, &Session->Queues[q], FALSE);
            }
            continue;
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ==================== 会话销毁（仅由唯一摘取者调用，PASSIVE_LEVEL） ==================== */

static VOID FspRingDestroySession(
    FSP_FSVOL_DEVICE_EXTENSION *Ext,
    FSP_RING_SESSION *Session,
    BOOLEAN Published,
    FSP_RING_STATS *OutFinalStats)
{
    if (Published)
        FspRingBeginDrainAllQueues(Session);
    else
        InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);

    InterlockedExchange(&Session->StopRequested, 1);
    FspRingWakeAllQueuesForStop(Session);

    if (Published)
    {
        if (0 != Ext->RingPublishRundown)
            ExWaitForRundownProtectionReleaseCacheAware(Ext->RingPublishRundown);
        if (0 != Ext->RingDoorbellRundown)
            ExWaitForRundownProtectionReleaseCacheAware(Ext->RingDoorbellRundown);
        Ext->RingRundownNeedsReinit = TRUE;
    }

    KeSetEvent(&Session->WatchdogStopEvent, IO_NO_INCREMENT, FALSE);
    if (0 != Session->WatchdogThreadObject)
    {
        KeWaitForSingleObject(Session->WatchdogThreadObject, Executive, KernelMode, FALSE, 0);
        ObDereferenceObject(Session->WatchdogThreadObject);
        Session->WatchdogThreadObject = 0;
    }

    /* 仅对已发布会话执行 CQ 冲刷、共享 PendingCsq 取消与在途 IRP 取消（RING2C-01） */
    if (Published)
    {
        if (0 != Session->Queues &&
            0 == ReadAcquire(&Session->ProcessExited) &&
            0 == ReadAcquire(&Session->Faulted) &&
            0 != Session->OwnerProcess &&
            STATUS_PENDING == PsGetProcessExitStatus(Session->OwnerProcess))
        {
            for (UINT32 q = 0; q < Session->QueueCount; q++)
            {
                if (Session->Queues[q].Initialized && 0 != Session->Queues[q].Header)
                    FspRingDrainCqOnce(Session, &Session->Queues[q]);
            }
            FspRingDrainRetriedIoq(Session);
        }

        FspRingCancelPendingIrps(Session);

        if (0 != Session->Queues)
        {
            for (UINT32 q = 0; q < Session->QueueCount; q++)
            {
                if (Session->Queues[q].Initialized)
                    FspRingCancelQueueIrps(Session, &Session->Queues[q], TRUE);
            }
        }

        FspRingMirrorStats(Session);
        if (0 != OutFinalStats)
            FspRingSnapshotStats(Session, OutFinalStats);
    }

    if (0 != Session->UserViewBase && 0 != Session->OwnerProcess)
    {
        if (STATUS_PENDING == PsGetProcessExitStatus(Session->OwnerProcess))
        {
            BOOLEAN NeedAttach = (PsGetCurrentProcess() != Session->OwnerProcess);
            KAPC_STATE ApcState;
            if (NeedAttach)
                KeStackAttachProcess(Session->OwnerProcess, &ApcState);
            (VOID)ZwUnmapViewOfSection(ZwCurrentProcess(), Session->UserViewBase);
            if (NeedAttach)
                KeUnstackDetachProcess(&ApcState);
        }
        Session->UserViewBase = 0;
    }

    if (0 != Session->SectionMdl)
    {
        MmUnlockPages(Session->SectionMdl);
        IoFreeMdl(Session->SectionMdl);
        Session->SectionMdl = 0;
        Session->KernelViewBase = 0;
    }
    if (0 != Session->KernelSectionView)
    {
        MmUnmapViewInSystemSpace(Session->KernelSectionView);
        Session->KernelSectionView = 0;
    }
    if (0 != Session->SectionObject)
    {
        ObDereferenceObject(Session->SectionObject);
        Session->SectionObject = 0;
    }

    if (0 != Session->OwnerProcess)
    {
        ObDereferenceObject(Session->OwnerProcess);
        Session->OwnerProcess = 0;
    }

    FspRingSessionRelease(Session);
}

/* ==================== 卷生命周期钩子 ==================== */

VOID FspRingVolumeStop(PDEVICE_OBJECT FsvolDeviceObject, BOOLEAN CancelIrps)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!Ext->InitDoneRing)
        return;

    if (CancelIrps)
    {
        /* RING2C-02：在 RingLock 下先关闭新 ATTACH 准入，再摘除已发布会话 */
        KIRQL Irql;
        KeAcquireSpinLock(&Ext->RingLock, &Irql);
        Ext->RingStopped = TRUE;
        KeReleaseSpinLock(&Ext->RingLock, Irql);

        FspRingVolumeDetachInternal(FsvolDeviceObject, 0, TRUE, 0);
        return;
    }

    FSP_RING_SESSION *Session = FspRingAcquirePublishRef(Ext);
    if (0 != Session)
    {
        FspRingBeginDrainAllQueues(Session);
        FspRingReleasePublishRef(Ext);
    }
}

static VOID FspRingVolumeDetachInternal(
    PDEVICE_OBJECT FsvolDeviceObject,
    PVOID TargetSession,
    BOOLEAN CancelIrps,
    FSP_RING_STATS *OutFinalStats)
{
    UNREFERENCED_PARAMETER(CancelIrps);
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!Ext->InitDoneRing)
        return;

    KIRQL Irql;
    BOOLEAN WaitOtherDetach = FALSE;
    FSP_RING_SESSION *Session = 0;

    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    if (0 != Ext->RingSession && (0 == TargetSession || Ext->RingSession == (FSP_RING_SESSION *)TargetSession))
    {
        Session = Ext->RingSession;
        WritePointerRelease((PVOID volatile *)&Ext->RingSession, 0);
        Ext->RingDetaching = TRUE;
        KeClearEvent(&Ext->RingDetachDoneEvent);
    }
    else if (Ext->RingDetaching)
    {
        WaitOtherDetach = TRUE;
    }
    KeReleaseSpinLock(&Ext->RingLock, Irql);

    if (0 != Session)
    {
        FspRingDestroySession(Ext, Session, TRUE, OutFinalStats);

        KeAcquireSpinLock(&Ext->RingLock, &Irql);
        Ext->RingDetaching = FALSE;
        KeSetEvent(&Ext->RingDetachDoneEvent, IO_NO_INCREMENT, FALSE);
        KeReleaseSpinLock(&Ext->RingLock, Irql);
    }
    else if (WaitOtherDetach && 0 == TargetSession)
    {
        KeWaitForSingleObject(&Ext->RingDetachDoneEvent, Executive, KernelMode, FALSE, 0);
    }
}

VOID FspRingVolumeDetach(PDEVICE_OBJECT FsvolDeviceObject, BOOLEAN CancelIrps)
{
    FspRingVolumeDetachInternal(FsvolDeviceObject, 0, CancelIrps, 0);
}

VOID FspRingVolumeFini(PDEVICE_OBJECT FsvolDeviceObject)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!Ext->InitDoneRing)
        return;

    KIRQL Irql;
    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    Ext->RingStopped = TRUE;
    KeReleaseSpinLock(&Ext->RingLock, Irql);

    FspRingVolumeDetachInternal(FsvolDeviceObject, 0, TRUE, 0);

    if (0 != Ext->RingPublishRundown)
    {
        ExFreeCacheAwareRundownProtection(Ext->RingPublishRundown);
        Ext->RingPublishRundown = 0;
    }
    if (0 != Ext->RingDoorbellRundown)
    {
        ExFreeCacheAwareRundownProtection(Ext->RingDoorbellRundown);
        Ext->RingDoorbellRundown = 0;
    }
    Ext->RingRundownNeedsReinit = FALSE;
}

/* ==================== 控制面与 FastIo Doorbell 核心 ==================== */

static NTSTATUS FspRingIoctlQueryCaps(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(FSP_RING_CAPS))
        return STATUS_BUFFER_TOO_SMALL;

    FSP_RING_CAPS *Caps = (FSP_RING_CAPS *)Irp->AssociatedIrp.SystemBuffer;
    RtlZeroMemory(Caps, sizeof(*Caps));
    Caps->Version = FSP_RING_PROTOCOL_VERSION;
    Caps->Capabilities =
        FSP_RING_CAP_READ_WRITE_QINFO |
        FSP_RING_CAP_LARGE_SLOTS |
        FSP_RING_CAP_EVENT_DOORBELL |
        FSP_RING_CAP_DIAG_COUNTERS |
        FSP_RING_CAP_MULTI_QUEUE |
        FSP_RING_CAP_FASTIO_INLINE |
        FSP_RING_CAP_PULL_SHARED_SQ |
        FSP_RING_CAP_LIFO_WAKEUP |
        FSP_RING_CAP_CONCURRENT_NONCACHED_WRITE |
        FSP_RING_CAP_ASYNC_OOO_COMPLETE |
        FSP_RING_CAP_FLUSH_SETINFO_QDIR |
        FSP_RING_CAP_SEMANTIC_HINTS |
        FSP_RING_CAP_ZERO_MDL_WRITE |
        FSP_RING_CAP_PER_FILE_POLICY |
        FSP_RING_CAP_VOL_CONTROL_EXT;
    Caps->MaxQueues = FSP_RING_MAX_QUEUES;
    Caps->DefaultQueues = FSP_RING_DEFAULT_QUEUES;
    Caps->MinQueueDepth = FSP_RING_MIN_QUEUE_DEPTH;
    Caps->MaxQueueDepth = FSP_RING_MAX_QUEUE_DEPTH;
    Caps->DefaultQueueDepth = FSP_RING_DEFAULT_QUEUE_DEPTH;
    Caps->SmallSlotSize = FSP_RING_SMALL_SLOT_SIZE;
    Caps->MaxSmallSlots = FSP_RING_MAX_SMALL_SLOTS;
    Caps->DefaultSmallSlots = FSP_RING_DEFAULT_SMALL_SLOTS;
    Caps->LargeSlotSize = FSP_RING_LARGE_SLOT_SIZE;
    Caps->MaxLargeSlots = FSP_RING_MAX_LARGE_SLOTS;
    Caps->DefaultLargeSlots = FSP_RING_DEFAULT_LARGE_SLOTS;
    Caps->MaxPayloadSize = FSP_RING_MAX_PAYLOAD_SIZE;
    Caps->AuxSlotSize = FSP_RING_AUX_SLOT_SIZE;
    Caps->MaxAuxSlots = FSP_RING_MAX_AUX_SLOTS;
    Caps->DefaultAuxSlots = FSP_RING_DEFAULT_AUX_SLOTS;
    Caps->Reserved0 = 0;

    Irp->IoStatus.Information = sizeof(*Caps);
    return STATUS_SUCCESS;
}

static NTSTATUS FspRingIoctlAttach(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    if (UserMode != Irp->RequestorMode)
        return STATUS_ACCESS_DENIED;
    if (IrpSp->Parameters.DeviceIoControl.InputBufferLength < sizeof(FSP_RING_ATTACH_IN))
        return STATUS_INVALID_PARAMETER;
    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(FSP_RING_ATTACH_OUT))
        return STATUS_BUFFER_TOO_SMALL;

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!Ext->InitDoneRing)
        return STATUS_INVALID_DEVICE_STATE;

    if (0 != Ext->VolumeOwnerProcessId && PsGetCurrentProcessId() != Ext->VolumeOwnerProcessId)
        return STATUS_ACCESS_DENIED;

    FSP_RING_ATTACH_IN In;
    RtlCopyMemory(&In, Irp->AssociatedIrp.SystemBuffer, sizeof(In));

    if (FSP_RING_PROTOCOL_VERSION != In.Version)
        return STATUS_REVISION_MISMATCH;
    if (0 != In.Flags || 0 != In.Reserved0)
        return STATUS_INVALID_PARAMETER;

    UINT32 QueueCount = (0 == In.QueueCount) ? FSP_RING_DEFAULT_QUEUES : In.QueueCount;
    if (QueueCount < FSP_RING_MIN_QUEUES || QueueCount > FSP_RING_MAX_QUEUES)
        return STATUS_INVALID_PARAMETER;

    UINT32 SqDepth = (0 == In.SqDepth) ? FSP_RING_DEFAULT_QUEUE_DEPTH : In.SqDepth;
    UINT32 CqDepth = (0 == In.CqDepth) ? FSP_RING_DEFAULT_QUEUE_DEPTH : In.CqDepth;
    UINT32 SmallSlots = (0 == In.SmallSlotCount) ? FSP_RING_DEFAULT_SMALL_SLOTS : In.SmallSlotCount;
    UINT32 LargeSlots = (0 == In.LargeSlotCount) ? FSP_RING_DEFAULT_LARGE_SLOTS : In.LargeSlotCount;
    UINT32 MaxPullBatch = (0 == In.MaxPullBatch) ? FSP_RING_DEFAULT_PULL_BATCH : In.MaxPullBatch;
    UINT32 AuxSlots = (0 == In.AuxSlotCount) ? FSP_RING_DEFAULT_AUX_SLOTS : In.AuxSlotCount;

    if (!FspRingIsPowerOfTwo(SqDepth) || SqDepth < FSP_RING_MIN_QUEUE_DEPTH || SqDepth > FSP_RING_MAX_QUEUE_DEPTH)
        return STATUS_INVALID_PARAMETER;
    if (!FspRingIsPowerOfTwo(CqDepth) || CqDepth < FSP_RING_MIN_QUEUE_DEPTH || CqDepth > FSP_RING_MAX_QUEUE_DEPTH)
        return STATUS_INVALID_PARAMETER;
    if (SmallSlots < FSP_RING_MIN_SMALL_SLOTS || SmallSlots > FSP_RING_MAX_SMALL_SLOTS)
        return STATUS_INVALID_PARAMETER;
    if (LargeSlots < FSP_RING_MIN_LARGE_SLOTS || LargeSlots > FSP_RING_MAX_LARGE_SLOTS)
        return STATUS_INVALID_PARAMETER;
    if (MaxPullBatch < 1U || MaxPullBatch > FSP_RING_MAX_PULL_BATCH)
        return STATUS_INVALID_PARAMETER;
    if (AuxSlots < FSP_RING_MIN_AUX_SLOTS || AuxSlots > FSP_RING_MAX_AUX_SLOTS)
        return STATUS_INVALID_PARAMETER;

    SIZE_T SqBytes = 0, CqBytes = 0, SmallBytes = 0, LargeBytes = 0, AuxBytes = 0;
    SIZE_T SqOffset = FSP_RING_PAGE_SIZE;
    SIZE_T CqOffset = 0, SmallOffset = 0, LargeOffset = 0, AuxOffset = 0, QueueStride = 0, TotalSize = 0;

    if (!NT_SUCCESS(RtlSizeTMult(SqDepth, sizeof(FSP_RING_SQE), &SqBytes)) ||
        !NT_SUCCESS(RtlSizeTMult(CqDepth, sizeof(FSP_RING_CQE), &CqBytes)) ||
        !NT_SUCCESS(RtlSizeTMult(SmallSlots, FSP_RING_SMALL_SLOT_SIZE, &SmallBytes)) ||
        !NT_SUCCESS(RtlSizeTMult(LargeSlots, FSP_RING_LARGE_SLOT_SIZE, &LargeBytes)) ||
        !NT_SUCCESS(RtlSizeTMult(AuxSlots, FSP_RING_AUX_SLOT_SIZE, &AuxBytes)))
        return STATUS_INTEGER_OVERFLOW;

    SqBytes = FSP_FSCTL_ALIGN_UP(SqBytes, FSP_RING_PAGE_SIZE);
    CqBytes = FSP_FSCTL_ALIGN_UP(CqBytes, FSP_RING_PAGE_SIZE);
    AuxBytes = FSP_FSCTL_ALIGN_UP(AuxBytes, FSP_RING_PAGE_SIZE);

    if (!NT_SUCCESS(RtlSizeTAdd(SqOffset, SqBytes, &CqOffset)) ||
        !NT_SUCCESS(RtlSizeTAdd(CqOffset, CqBytes, &SmallOffset)) ||
        !NT_SUCCESS(RtlSizeTAdd(SmallOffset, SmallBytes, &LargeOffset)) ||
        !NT_SUCCESS(RtlSizeTAdd(LargeOffset, LargeBytes, &AuxOffset)) ||
        !NT_SUCCESS(RtlSizeTAdd(AuxOffset, AuxBytes, &QueueStride)) ||
        !NT_SUCCESS(RtlSizeTMult(QueueStride, QueueCount, &TotalSize)))
        return STATUS_INTEGER_OVERFLOW;

    if (TotalSize > FSP_RING_MAX_SECTION_SIZE)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (!FspDeviceReference(FsvolDeviceObject))
        return STATUS_CANCELLED;

    NTSTATUS Status = STATUS_SUCCESS;
    FSP_RING_SESSION *Session = 0;
    HANDLE SectionHandle = 0;
    HANDLE ThreadHandle = 0;
    BOOLEAN AttachingReserved = FALSE;
    BOOLEAN DeviceRefTransferred = FALSE;
    UINT32 NextEpoch = 0;
    KIRQL Irql;

    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    if (Ext->VolumeDeleted || Ext->RingStopped || FspIoqStopped(Ext->Ioq))
    {
        Status = STATUS_CANCELLED;
    }
    else if (0 != Ext->RingSession || Ext->RingAttaching || Ext->RingDetaching)
    {
        Status = STATUS_ALREADY_COMMITTED;
    }
    else
    {
        Ext->RingAttaching = TRUE;
        AttachingReserved = TRUE;
        Ext->RingEpochSeq = (Ext->RingEpochSeq + 1U) & 0xFFFFU;
        if (0 == Ext->RingEpochSeq)
            Ext->RingEpochSeq = 1U;
        NextEpoch = Ext->RingEpochSeq;
    }
    KeReleaseSpinLock(&Ext->RingLock, Irql);

    if (!NT_SUCCESS(Status))
        goto fail_passive;

    ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    if (0 == Ext->RingPublishRundown)
    {
        Ext->RingPublishRundown = ExAllocateCacheAwareRundownProtection(
            NonPagedPoolNx, FSP_ALLOC_INTERNAL_TAG);
        if (0 == Ext->RingPublishRundown)
        {
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail_passive;
        }
    }
    if (0 == Ext->RingDoorbellRundown)
    {
        Ext->RingDoorbellRundown = ExAllocateCacheAwareRundownProtection(
            NonPagedPoolNx, FSP_ALLOC_INTERNAL_TAG);
        if (0 == Ext->RingDoorbellRundown)
        {
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail_passive;
        }
    }

    Session = (FSP_RING_SESSION *)FspAllocNonPaged(sizeof(*Session));
    if (0 == Session)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_passive;
    }
    RtlZeroMemory(Session, sizeof(*Session));

    Session->FsvolDeviceObject = FsvolDeviceObject;
    Session->SessionRefCount = 1;
    DeviceRefTransferred = TRUE;
    Session->OwnerProcess = PsGetCurrentProcess();
    ObReferenceObject(Session->OwnerProcess);
    Session->OwnerProcessId = PsGetCurrentProcessId();
    Session->QueueCount = QueueCount;
    Session->MaxInflight = SqDepth;
    Session->MaxPullBatch = MaxPullBatch;
    Session->ActiveWorkers = (LONG)QueueCount;

    KeInitializeSpinLock(&Session->PendingLock);
    InitializeListHead(&Session->PendingList);
    IoCsqInitializeEx(&Session->PendingCsq,
        FspRingPendingInsertIrpEx,
        FspRingPendingRemoveIrp,
        FspRingPendingPeekNextIrp,
        FspRingPendingAcquireLock,
        FspRingPendingReleaseLock,
        FspRingPendingCompleteCanceledIrp);
    KeInitializeEvent(&Session->StopWaitEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Session->WatchdogStopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Session->FaultedEvent, NotificationEvent, FALSE);
    KeInitializeSpinLock(&Session->CancelListLock);
    InitializeListHead(&Session->CancelList);
    Session->CancelWorkQueued = FALSE;
    Session->CancelIoWorkItem = IoAllocateWorkItem(FsvolDeviceObject);
    if (0 == Session->CancelIoWorkItem)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_passive;
    }
    FspRingSumVolZeroMdlStats(Ext, &Session->BaseZeroMdlWriteHits, &Session->BaseZeroMdlWriteFallbacks);

    /* RING2C-07：显式 64 B 运行时对齐分配每工作线程结构体数组 */
    Session->QueuesRaw = FspAllocNonPaged(sizeof(FSP_RING_QUEUE) * QueueCount + FSP_RING_CACHELINE_SIZE);
    if (0 == Session->QueuesRaw)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_passive;
    }
    Session->Queues = (FSP_RING_QUEUE *)(((UINT_PTR)Session->QueuesRaw + (FSP_RING_CACHELINE_SIZE - 1U)) &
                                         ~(UINT_PTR)(FSP_RING_CACHELINE_SIZE - 1U));
    RtlZeroMemory(Session->Queues, sizeof(FSP_RING_QUEUE) * QueueCount);

    /* RING2C-01：先无失败地完整初始化全部工作线程的锁与内核私有唤醒事件，再执行可能失败的分配 */
    for (UINT32 q = 0; q < QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        Q->QueueId = q;
        KeInitializeSpinLock(&Q->SqLock);
        KeInitializeSpinLock(&Q->CqLock);
        KeInitializeSpinLock(&Q->PoolLock);
        KeInitializeEvent(&Q->WakeEvent, SynchronizationEvent, FALSE);
        Q->Initialized = TRUE;
    }

    for (UINT32 q = 0; q < QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];

        Q->Inflight = (FSP_RING_INFLIGHT_ENTRY *)FspAllocNonPaged(
            sizeof(FSP_RING_INFLIGHT_ENTRY) * SqDepth);
        Q->FreeInflightStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * SqDepth);
        Q->FreeSmallStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * SmallSlots);
        Q->FreeLargeStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * LargeSlots);
        Q->FreeAuxStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * AuxSlots);
        if (0 == Q->Inflight || 0 == Q->FreeInflightStack ||
            0 == Q->FreeSmallStack || 0 == Q->FreeLargeStack || 0 == Q->FreeAuxStack)
        {
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail_passive;
        }

        RtlZeroMemory(Q->Inflight, sizeof(FSP_RING_INFLIGHT_ENTRY) * SqDepth);
        for (UINT32 i = 0; i < SqDepth; i++)
        {
            Q->Inflight[i].SlotIndex = i;
            Q->Inflight[i].Generation = 0;
            Q->Inflight[i].DataSlotId = FSP_RING_SLOT_NONE;
            Q->Inflight[i].DataSlotOwnerQueue = q;
            Q->Inflight[i].StateAndGen = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_FREE, 0);
            Q->FreeInflightStack[i] = SqDepth - 1U - i;
        }
        Q->FreeInflightTop = SqDepth;

        for (UINT32 i = 0; i < SmallSlots; i++)
            Q->FreeSmallStack[i] = SmallSlots - 1U - i;
        Q->FreeSmallTop = SmallSlots;

        for (UINT32 i = 0; i < LargeSlots; i++)
            Q->FreeLargeStack[i] = LargeSlots - 1U - i;
        Q->FreeLargeTop = LargeSlots;

        for (UINT32 i = 0; i < AuxSlots; i++)
            Q->FreeAuxStack[i] = AuxSlots - 1U - i;
        Q->FreeAuxTop = AuxSlots;
    }

    OBJECT_ATTRIBUTES ObjAttr;
    LARGE_INTEGER SectionMaxSize;
    SectionMaxSize.QuadPart = (LONGLONG)TotalSize;
    InitializeObjectAttributes(&ObjAttr, 0, OBJ_KERNEL_HANDLE, 0, 0);

    Status = ZwCreateSection(
        &SectionHandle,
        SECTION_MAP_READ | SECTION_MAP_WRITE,
        &ObjAttr,
        &SectionMaxSize,
        PAGE_READWRITE,
        SEC_COMMIT,
        0);
    if (!NT_SUCCESS(Status))
        goto fail_passive;

    Status = ObReferenceObjectByHandle(
        SectionHandle,
        SECTION_MAP_READ | SECTION_MAP_WRITE,
        0,
        KernelMode,
        &Session->SectionObject,
        0);
    if (!NT_SUCCESS(Status))
        goto fail_passive;

    SIZE_T KernelViewSize = TotalSize;
    Status = MmMapViewInSystemSpace(
        Session->SectionObject,
        &Session->KernelSectionView,
        &KernelViewSize);
    if (!NT_SUCCESS(Status))
        goto fail_passive;

    Session->SectionMdl = IoAllocateMdl(
        Session->KernelSectionView, (ULONG)TotalSize, FALSE, FALSE, 0);
    if (0 == Session->SectionMdl)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_passive;
    }

    try
    {
        MmProbeAndLockPages(Session->SectionMdl, KernelMode, IoModifyAccess);
    }
    except (EXCEPTION_EXECUTE_HANDLER)
    {
        IoFreeMdl(Session->SectionMdl);
        Session->SectionMdl = 0;
        Status = GetExceptionCode();
        goto fail_passive;
    }

    Session->KernelViewBase = MmGetSystemAddressForMdlSafe(
        Session->SectionMdl, NormalPagePriority | MdlMappingNoExecute);
    if (0 == Session->KernelViewBase)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_passive;
    }

    RtlZeroMemory(Session->KernelViewBase, TotalSize);

    Session->Epoch = NextEpoch;
    Session->SectionSize = TotalSize;
    Session->QueueStride = QueueStride;
    Session->SqCapacity = SqDepth;
    Session->SqMask = SqDepth - 1U;
    Session->CqCapacity = CqDepth;
    Session->CqMask = CqDepth - 1U;
    Session->SmallSlotCount = SmallSlots;
    Session->LargeSlotCount = LargeSlots;
    Session->AuxSlotCount = AuxSlots;
    Session->HeaderOffset = FSP_RING_HEADER_OFFSET;
    Session->StatsOffset = FSP_RING_STATS_OFFSET;
    Session->SqOffset = SqOffset;
    Session->CqOffset = CqOffset;
    Session->SmallSlotsOffset = SmallOffset;
    Session->LargeSlotsOffset = LargeOffset;
    Session->AuxSlotsOffset = AuxOffset;
    Session->SharedStats = (FSP_RING_STATS *)((PUINT8)Session->KernelViewBase + Session->StatsOffset);

    for (UINT32 q = 0; q < QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        UINT64 BaseOff = (UINT64)q * (UINT64)QueueStride;
        PUINT8 BasePtr = (PUINT8)Session->KernelViewBase + BaseOff;

        Q->QueueBaseOffset = BaseOff;
        Q->SmallSlotsBaseOffset = BaseOff + SmallOffset;
        Q->LargeSlotsBaseOffset = BaseOff + LargeOffset;
        Q->AuxSlotsBaseOffset = BaseOff + AuxOffset;
        Q->Header = (FSP_RING_QUEUE_HEADER *)(BasePtr + FSP_RING_HEADER_OFFSET);
        Q->SqEntries = (FSP_RING_SQE *)(BasePtr + SqOffset);
        Q->CqEntries = (FSP_RING_CQE *)(BasePtr + CqOffset);

        Q->Header->Magic = FSP_RING_MAGIC;
        Q->Header->Version = FSP_RING_PROTOCOL_VERSION;
        Q->Header->QueueId = q;
        Q->Header->SqCapacity = SqDepth;
        Q->Header->SqMask = SqDepth - 1U;
        Q->Header->CqCapacity = CqDepth;
        Q->Header->CqMask = CqDepth - 1U;
        Q->Header->SmallSlotCount = SmallSlots;
        Q->Header->SmallSlotSize = FSP_RING_SMALL_SLOT_SIZE;
        Q->Header->LargeSlotCount = LargeSlots;
        Q->Header->LargeSlotSize = FSP_RING_LARGE_SLOT_SIZE;
        Q->Header->Epoch = Session->Epoch;
        Q->Header->KernelState = FSP_RING_STATE_ACTIVE;
        Q->Header->UserState = FSP_RING_USER_INIT;
        Q->Header->AuxSlotCount = AuxSlots;
        Q->Header->AuxSlotSize = FSP_RING_AUX_SLOT_SIZE;
    }
    Session->State = FSP_RING_STATE_ACTIVE;

    SIZE_T UserViewSize = TotalSize;
    Status = ZwMapViewOfSection(
        SectionHandle,
        ZwCurrentProcess(),
        &Session->UserViewBase,
        0,
        TotalSize,
        0,
        &UserViewSize,
        ViewUnmap,
        0,
        PAGE_READWRITE);
    ZwClose(SectionHandle);
    SectionHandle = 0;
    if (!NT_SUCCESS(Status))
        goto fail_passive;

    Status = PsCreateSystemThread(
        &ThreadHandle,
        THREAD_ALL_ACCESS,
        0,
        0,
        0,
        FspRingProcessWatchdogThread,
        Session);
    if (!NT_SUCCESS(Status))
        goto fail_passive;

    Status = ObReferenceObjectByHandle(
        ThreadHandle,
        SYNCHRONIZE,
        *PsThreadType,
        KernelMode,
        (PVOID *)&Session->WatchdogThreadObject,
        0);
    if (!NT_SUCCESS(Status))
    {
        KeSetEvent(&Session->WatchdogStopEvent, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(ThreadHandle, FALSE, 0);
        ZwClose(ThreadHandle);
        ThreadHandle = 0;
        goto fail_passive;
    }
    ZwClose(ThreadHandle);
    ThreadHandle = 0;

    FSP_RING_ATTACH_OUT LocalOut;
    RtlZeroMemory(&LocalOut, sizeof(LocalOut));
    LocalOut.Version = FSP_RING_PROTOCOL_VERSION;
    LocalOut.Epoch = Session->Epoch;
    LocalOut.QueueCount = QueueCount;
    LocalOut.SectionSize = TotalSize;
    LocalOut.QueueStride = QueueStride;
    LocalOut.UserMappingAddress = (UINT64)(UINT_PTR)Session->UserViewBase;
    LocalOut.HeaderOffset = Session->HeaderOffset;
    LocalOut.StatsOffset = Session->StatsOffset;
    LocalOut.SqOffset = Session->SqOffset;
    LocalOut.CqOffset = Session->CqOffset;
    LocalOut.SmallSlotsOffset = Session->SmallSlotsOffset;
    LocalOut.LargeSlotsOffset = Session->LargeSlotsOffset;
    LocalOut.AuxSlotsOffset = Session->AuxSlotsOffset;
    LocalOut.SqCapacity = SqDepth;
    LocalOut.CqCapacity = CqDepth;
    LocalOut.SmallSlotCount = SmallSlots;
    LocalOut.SmallSlotSize = FSP_RING_SMALL_SLOT_SIZE;
    LocalOut.LargeSlotCount = LargeSlots;
    LocalOut.LargeSlotSize = FSP_RING_LARGE_SLOT_SIZE;
    LocalOut.AuxSlotCount = AuxSlots;
    LocalOut.AuxSlotSize = FSP_RING_AUX_SLOT_SIZE;

    /* RING2C-06：仅对已经历 ExWaitForRundownProtectionReleaseCacheAware 的 rundown 执行 ReInitialize */
    if (Ext->RingRundownNeedsReinit)
    {
        ExReInitializeRundownProtectionCacheAware(Ext->RingPublishRundown);
        ExReInitializeRundownProtectionCacheAware(Ext->RingDoorbellRundown);
        Ext->RingRundownNeedsReinit = FALSE;
    }

    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    if (Ext->VolumeDeleted || Ext->RingStopped || FspIoqStopped(Ext->Ioq))
    {
        Status = STATUS_CANCELLED;
    }
    else
    {
        WritePointerRelease((PVOID volatile *)&Ext->RingSession, Session);
        Ext->RingAttaching = FALSE;
        AttachingReserved = FALSE;
    }
    KeReleaseSpinLock(&Ext->RingLock, Irql);

    if (!NT_SUCCESS(Status))
        goto fail_passive;

    RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &LocalOut, sizeof(LocalOut));
    Irp->IoStatus.Information = sizeof(LocalOut);
    return STATUS_SUCCESS;

fail_passive:
    if (0 != SectionHandle)
        ZwClose(SectionHandle);

    if (0 != Session)
        FspRingDestroySession(Ext, Session, FALSE, 0);
    else if (!DeviceRefTransferred)
        FspDeviceDereference(FsvolDeviceObject);

    /* RING2C-02：待未发布会话回滚彻底完成后再释放 RingAttaching 预约 */
    if (AttachingReserved)
    {
        KeAcquireSpinLock(&Ext->RingLock, &Irql);
        Ext->RingAttaching = FALSE;
        KeReleaseSpinLock(&Ext->RingLock, Irql);
    }

    return Status;
}

static NTSTATUS FspRingDoorbellCore(
    PDEVICE_OBJECT FsvolDeviceObject,
    const FSP_RING_DOORBELL_IN *In,
    FSP_RING_DOORBELL_OUT *Out,
    BOOLEAN IsFastIo)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!Ext->InitDoneRing)
        return STATUS_INVALID_DEVICE_STATE;

    UINT32 Flags = In->Flags;
    UINT32 QueueId = In->QueueId;

    if (0 != In->Reserved0 || 0 != (Flags & ~FSP_RING_DOORBELL_VALID_FLAGS))
        return STATUS_INVALID_PARAMETER;

    FSP_RING_SESSION *Session = FspRingAcquireDoorbellRef(Ext);
    if (0 == Session)
        return STATUS_DEVICE_NOT_CONNECTED;

    BOOLEAN AllQueues =
        (0 != (Flags & FSP_RING_DOORBELL_FLAG_ALL_QUEUES)) ||
        (FSP_RING_QUEUE_ALL == QueueId);

    if (AllQueues && 0 != (Flags & (FSP_RING_DOORBELL_FLAG_WAIT_SQ | FSP_RING_DOORBELL_FLAG_PULL_SQ)))
    {
        FspRingReleaseDoorbellRef(Ext);
        return STATUS_INVALID_PARAMETER;
    }

    if (!AllQueues && QueueId >= Session->QueueCount)
    {
        FspRingReleaseDoorbellRef(Ext);
        return STATUS_INVALID_PARAMETER;
    }

    FSP_RING_QUEUE *TargetQ = &Session->Queues[AllQueues ? 0U : QueueId];
    InterlockedIncrement64(&TargetQ->DoorbellCalls);
    if (IsFastIo)
        InterlockedIncrement64(&TargetQ->FastIoDoorbellCalls);

    NTSTATUS Status = STATUS_SUCCESS;

    if (0 != (Flags & FSP_RING_DOORBELL_FLAG_BEGIN_DRAIN))
        FspRingBeginDrainAllQueues(Session);

    if (0 != (Flags & FSP_RING_DOORBELL_FLAG_CANCEL_OLDEST))
    {
        UINT32 qStart = AllQueues ? 0U : QueueId;
        UINT32 qEnd = AllQueues ? Session->QueueCount : (QueueId + 1U);
        BOOLEAN CancelledOne = FALSE;

        for (UINT32 q = qStart; q < qEnd && !CancelledOne; q++)
        {
            FSP_RING_QUEUE *Q = &Session->Queues[q];
            for (UINT32 i = 0; i < Session->MaxInflight; i++)
            {
                FSP_RING_INFLIGHT_ENTRY *Entry = &Q->Inflight[i];
                LONG curSg = InterlockedCompareExchange(&Entry->StateAndGen, 0, 0);
                if (FSP_RING_ENTRY_INFLIGHT != FSP_RING_GET_STATE(curSg))
                    continue;

                UINT32 gen = FSP_RING_GET_GEN(curSg);
                LONG cancelingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING, gen);
                if (InterlockedCompareExchange(&Entry->StateAndGen, cancelingSg, curSg) == curSg)
                {
                    PIRP CancelIrp = Entry->Irp;
                    Entry->Irp = 0;
                    InterlockedDecrement(&Q->ActiveInflight);
                    InterlockedDecrement(&Session->TotalActiveInflight);
                    InterlockedDecrement(&Ext->RingInFlightAll);
                    if (0 != CancelIrp)
                    {
                        InterlockedIncrement64(&Q->RingCancelled);
                        FspIopCompleteCanceledIrp(CancelIrp);
                    }

                    LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, gen);
                    LONG cancelingCqeSeenSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING_CQE_SEEN, gen);
                    LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, gen);
                    /* RING2D-04：单字原子交接；若在取消期间同代 CQE 已先到达，立刻归还槽位 */
                    LONG prevAfter = InterlockedCompareExchange(&Entry->StateAndGen, canceledWaitSg, cancelingSg);
                    if (prevAfter == cancelingCqeSeenSg)
                    {
                        if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, cancelingCqeSeenSg) == cancelingCqeSeenSg)
                            FspRingReleaseEntryAndSlot(Session, Q, Entry);
                    }
                    CancelledOne = TRUE;
                    break;
                }
            }
        }
    }

    ULONG DrainedCount = 0;

    if (0 != (Flags & (FSP_RING_DOORBELL_FLAG_DRAIN_CQ | FSP_RING_DOORBELL_FLAG_WAKE)))
    {
        if (AllQueues)
        {
            for (UINT32 q = 0; q < Session->QueueCount; q++)
                DrainedCount += FspRingDrainCqOnce(Session, &Session->Queues[q]);
        }
        else
        {
            DrainedCount += FspRingDrainCqOnce(Session, TargetQ);
        }

        if (0 != FspIoqRetriedIrpCount(Ext->Ioq))
            (VOID)FspRingDrainRetriedIoq(Session);
    }

    if (0 != (Flags & (FSP_RING_DOORBELL_FLAG_WAIT_SQ | FSP_RING_DOORBELL_FLAG_PULL_SQ)))
    {
        /* RING2C-08：强制每工作线程切片仅允许单 Pull/Wait 者，杜绝并发篡改本地游标与唤醒状态 */
        if (0 != InterlockedCompareExchange(&TargetQ->WaitSqActive, 1, 0))
        {
            FspRingReleaseDoorbellRef(Ext);
            return STATUS_DEVICE_BUSY;
        }

        /* RING2C-12：单独 WAIT_SQ/PULL_SQ 若发现未消费 CQE 也先内联排空，绝不遗留未处理完成项 */
        if (0 == (Flags & (FSP_RING_DOORBELL_FLAG_DRAIN_CQ | FSP_RING_DOORBELL_FLAG_WAKE)) &&
            TargetQ->LocalCqHead != (UINT32)ReadAcquire(&TargetQ->Header->CqTail))
        {
            DrainedCount += FspRingDrainCqOnce(Session, TargetQ);
        }

        BOOLEAN WantWait = (0 != (Flags & FSP_RING_DOORBELL_FLAG_WAIT_SQ));
        BOOLEAN DidWork = (0 < DrainedCount);
        UINT32 EffectiveTimeoutMs =
            (0 == In->TimeoutMs) ? 10000U : ((In->TimeoutMs > 60000U) ? 60000U : In->TimeoutMs);
        UINT64 ExpirationTime = KeQueryInterruptTime() + (UINT64)EffectiveTimeoutMs * 10000ULL;
        BOOLEAN DidMicroRecheck = FALSE;

        UINT32 LoopIter = 0;
        for (;;)
        {
            /* 若私有 SQ 已有未消费项，或会话已停止/故障，立即返回用户态 */
            if ((UINT32)ReadAcquire(&TargetQ->PublishedSqTail) != (UINT32)ReadAcquire(&TargetQ->Header->SqHead) ||
                FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
                0 != ReadAcquire(&Session->StopRequested) ||
                0 != ReadAcquire(&Session->Faulted))
            {
                break;
            }

            /* RING2D-10：每轮回环入口复检截止时间，确保单次 WAIT_SQ 严格受 EffectiveTimeoutMs 有界 */
            if (LoopIter++ > 0 && KeQueryInterruptTime() >= ExpirationTime)
                break;

            /* 尝试从共享 PendingCsq 批量拉取 1..MaxPullBatch 条 IRP 直接写入本工作线程 SQ */
            ULONG Pulled = FspRingPullBatchForWorker(Session, TargetQ);
            if (0 < Pulled || !WantWait)
                break;

            /* 仅当本轮刚完成 >= 2 条批量 CQE（高 QD 饱和态）时执行极短跨核传播微复检（32 次 pause ~0.5us）；
             * 轻载 (200 IOPS)、中载 (2000 IOPS) 与 QD1 单条路径严格 0 自旋，杜绝空转。 */
            if (!DidMicroRecheck && DrainedCount >= 2U)
            {
                DidMicroRecheck = TRUE;
                BOOLEAN SawWork = FALSE;
                for (UINT32 sp = 0; sp < 32U; sp++)
                {
                    YieldProcessor();
                    if (ReadAcquire(&Session->PendingCount) > 0 ||
                        FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
                        0 != ReadAcquire(&Session->StopRequested) ||
                        0 != ReadAcquire(&Session->Faulted))
                    {
                        SawWork = TRUE;
                        break;
                    }
                }
                if (SawWork)
                    continue;
            }

            /* 再次检查是否残留待消费 CQE（保护本轮唤醒前无漏项） */
            if (TargetQ->LocalCqHead != (UINT32)ReadAcquire(&TargetQ->Header->CqTail))
            {
                ULONG ExtraDrained = FspRingDrainCqOnce(Session, TargetQ);
                DrainedCount += ExtraDrained;
                if (0 < ExtraDrained)
                    DidWork = TRUE;
                continue;
            }

            /* 锁外快照本工作线程槽位能力下界与归槽代号（零嵌套锁，且睡前复检归槽代号杜绝归槽漏唤醒窗口） */
            KIRQL Irql;
            BOOLEAN HasCap, AllowSmall, AllowLarge, AllowAux;
            LONG SlotEpochSnap = ReadAcquire(&TargetQ->SlotReturnEpoch);
            KeAcquireSpinLock(&TargetQ->PoolLock, &Irql);
            HasCap = (TargetQ->FreeInflightTop > 0);
            AllowSmall = (TargetQ->FreeSmallTop > 0);
            AllowLarge = (TargetQ->FreeLargeTop > 0);
            AllowAux = (TargetQ->FreeAuxTop > 0);
            KeReleaseSpinLock(&TargetQ->PoolLock, Irql);

            /* 在 PendingLock 下原子复检并压入 LIFO IdleStack：数学上彻底杜绝丢唤醒竞态 */
            BOOLEAN ShouldRetryPull = FALSE;
            BOOLEAN ShouldStop = FALSE;
            UINT32 WakeHelper = FSP_RING_QUEUE_ALL;

            KeAcquireSpinLock(&Session->PendingLock, &Irql);
            if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
                0 != ReadAcquire(&Session->StopRequested) ||
                0 != ReadAcquire(&Session->Faulted))
            {
                ShouldStop = TRUE;
            }
            else if (Session->PendingCount > 0 &&
                     (ReadAcquire(&TargetQ->SlotReturnEpoch) != SlotEpochSnap ||
                      (HasCap && FspRingHasEligiblePendingLocked(Session, AllowSmall, AllowLarge, AllowAux))))
            {
                ShouldRetryPull = TRUE;
            }
            else
            {
                if (Session->PendingCount > 0)
                {
                    /* 有待处理 IRP 但本工作线程无对应槽位（如取消后待回收槽）：唤醒另一名空闲同伴避免饥饿 */
                    InterlockedIncrement64(&TargetQ->SlotExhausted);
                    if (Session->IdleTop > 0)
                    {
                        LONG hIdx = InterlockedDecrement(&Session->IdleTop);
                        WakeHelper = Session->IdleStack[hIdx];
                        Session->WorkerIsIdle[WakeHelper] = FALSE;
                        InterlockedIncrement(&Session->ActiveWorkers);
                    }
                }
                ASSERT(!Session->WorkerIsIdle[QueueId]);
                /* 严格 LIFO 热核粘滞：刚完成真实 I/O 的热线程压入栈顶；
                 * 空闲超时重入的冷线程（DidWork==FALSE）沉入栈底，杜绝每 1 秒挤占栈顶导致轻载 4 核轮转。 */
                if (DidWork)
                {
                    LONG pushIdx = InterlockedIncrement(&Session->IdleTop) - 1;
                    Session->IdleStack[pushIdx] = QueueId;
                    if (ReadNoFence(&Session->PreferredPreCopyQueue) != (LONG)QueueId)
                        WriteNoFence(&Session->PreferredPreCopyQueue, (LONG)QueueId);
                }
                else
                {
                    LONG curTop = Session->IdleTop;
                    for (LONG i = curTop; i > 0; i--)
                        Session->IdleStack[i] = Session->IdleStack[i - 1];
                    Session->IdleStack[0] = QueueId;
                    InterlockedIncrement(&Session->IdleTop);
                }
                Session->WorkerIsIdle[QueueId] = TRUE;
                InterlockedDecrement(&Session->ActiveWorkers);
                KeClearEvent(&TargetQ->WakeEvent);
            }
            KeReleaseSpinLock(&Session->PendingLock, Irql);

            if (FSP_RING_QUEUE_ALL != WakeHelper)
            {
                InterlockedIncrement64(&Session->Queues[WakeHelper].UserWakeupsSignaled);
                KeSetEvent(&Session->Queues[WakeHelper].WakeEvent, IO_NO_INCREMENT, FALSE);
            }

            if (ShouldStop)
                break;
            if (ShouldRetryPull)
                continue;

            /* 计算有界剩余超时并在 FsRtlExitFileSystem 外执行可警报等待（保证 TerminateProcess 毫秒收敛） */
            UINT64 Now = KeQueryInterruptTime();
            if (ExpirationTime <= Now)
            {
                KeAcquireSpinLock(&Session->PendingLock, &Irql);
                FspRingRemoveWorkerFromIdleLocked(Session, QueueId);
                KeReleaseSpinLock(&Session->PendingLock, Irql);
                break;
            }

            LARGE_INTEGER Timeout;
            Timeout.QuadPart = (LONGLONG)Now - (LONGLONG)ExpirationTime;
            PVOID WaitObjects[2];
            WaitObjects[0] = &TargetQ->WakeEvent;
            WaitObjects[1] = &Session->StopWaitEvent;

            BOOLEAN LeftFs = KeAreApcsDisabled();
            if (LeftFs)
                FsRtlExitFileSystem();

            NTSTATUS WaitStatus = KeWaitForMultipleObjects(
                2, WaitObjects, WaitAny, Executive, KernelMode, TRUE, &Timeout, 0);

            if (LeftFs)
                FsRtlEnterFileSystem();

            /* 若因超时/停机/警报醒来而非由生产者从 IdleStack 弹出，立即将自己摘出 IdleStack */
            if (ReadAcquire((volatile LONG *)&Session->IdleTop) > 0 || Session->WorkerIsIdle[QueueId])
            {
                KeAcquireSpinLock(&Session->PendingLock, &Irql);
                FspRingRemoveWorkerFromIdleLocked(Session, QueueId);
                KeReleaseSpinLock(&Session->PendingLock, Irql);
            }

            if (STATUS_WAIT_1 == WaitStatus || STATUS_TIMEOUT == WaitStatus)
                break;

            if (STATUS_ALERTED == WaitStatus)
            {
                if (PsIsThreadTerminating(PsGetCurrentThread()) ||
                    FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
                    0 != ReadAcquire(&Session->StopRequested) ||
                    0 != ReadAcquire(&Session->Faulted))
                {
                    Status = STATUS_CANCELLED;
                    break;
                }
                continue;
            }

            /* STATUS_WAIT_0：被生产者 LIFO 唤醒 -> 在同一次 FastIo 内立即回环拉取新 SQE 返回用户态 */
            continue;
        }

        InterlockedExchange(&TargetQ->WaitSqActive, 0);
    }

    if (0 != Out)
    {
        RtlZeroMemory(Out, sizeof(*Out));
        Out->KernelState = ReadAcquire(&Session->State);
        Out->QueueCount = Session->QueueCount;
        FspRingSnapshotStats(Session, &Out->Stats);
    }

    FspRingReleaseDoorbellRef(Ext);
    return Status;
}

BOOLEAN FspRingFastDoorbell(
    PDEVICE_OBJECT FsvolDeviceObject,
    PVOID InputBuffer,
    ULONG InputBufferLength,
    PVOID OutputBuffer,
    ULONG OutputBufferLength,
    PIO_STATUS_BLOCK IoStatus)
{
    FSP_RING_DOORBELL_IN LocalIn;
    FSP_RING_DOORBELL_OUT LocalOut;
    BOOLEAN WantOut = (0 != OutputBuffer && OutputBufferLength >= sizeof(FSP_RING_DOORBELL_OUT));
    KPROCESSOR_MODE PrevMode = ExGetPreviousMode();

    RtlZeroMemory(&LocalIn, sizeof(LocalIn));
    if (0 != InputBufferLength)
    {
        if (0 == InputBuffer || InputBufferLength < sizeof(FSP_RING_DOORBELL_IN))
        {
            IoStatus->Status = STATUS_INVALID_PARAMETER;
            IoStatus->Information = 0;
            return TRUE;
        }
        try
        {
            if (UserMode == PrevMode)
                ProbeForRead(InputBuffer, sizeof(LocalIn), 1);
            RtlCopyMemory(&LocalIn, InputBuffer, sizeof(LocalIn));
        }
        except (EXCEPTION_EXECUTE_HANDLER)
        {
            IoStatus->Status = GetExceptionCode();
            IoStatus->Information = 0;
            return TRUE;
        }
    }
    else
    {
        LocalIn.Flags = FSP_RING_DOORBELL_FLAG_WAKE | FSP_RING_DOORBELL_FLAG_ALL_QUEUES;
        LocalIn.QueueId = FSP_RING_QUEUE_ALL;
    }

    if (WantOut && UserMode == PrevMode)
    {
        try
        {
            ProbeForWrite(OutputBuffer, sizeof(LocalOut), 1);
        }
        except (EXCEPTION_EXECUTE_HANDLER)
        {
            IoStatus->Status = GetExceptionCode();
            IoStatus->Information = 0;
            return TRUE;
        }
    }

    NTSTATUS Status = FspRingDoorbellCore(
        FsvolDeviceObject,
        &LocalIn,
        WantOut ? &LocalOut : 0,
        TRUE);

    if (NT_SUCCESS(Status) && WantOut)
    {
        try
        {
            RtlCopyMemory(OutputBuffer, &LocalOut, sizeof(LocalOut));
            IoStatus->Status = STATUS_SUCCESS;
            IoStatus->Information = sizeof(LocalOut);
        }
        except (EXCEPTION_EXECUTE_HANDLER)
        {
            IoStatus->Status = GetExceptionCode();
            IoStatus->Information = 0;
        }
    }
    else
    {
        IoStatus->Status = Status;
        IoStatus->Information = 0;
    }

    return TRUE;
}

static NTSTATUS FspRingIoctlDoorbell(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    FSP_RING_DOORBELL_IN LocalIn;
    RtlZeroMemory(&LocalIn, sizeof(LocalIn));

    if (0 != IrpSp->Parameters.DeviceIoControl.InputBufferLength)
    {
        if (IrpSp->Parameters.DeviceIoControl.InputBufferLength < sizeof(FSP_RING_DOORBELL_IN))
            return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(&LocalIn, Irp->AssociatedIrp.SystemBuffer, sizeof(LocalIn));
    }
    else
    {
        LocalIn.Flags = FSP_RING_DOORBELL_FLAG_WAKE | FSP_RING_DOORBELL_FLAG_ALL_QUEUES;
        LocalIn.QueueId = FSP_RING_QUEUE_ALL;
    }

    BOOLEAN WantOut = (IrpSp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(FSP_RING_DOORBELL_OUT));
    FSP_RING_DOORBELL_OUT LocalOut;

    NTSTATUS Status = FspRingDoorbellCore(
        FsvolDeviceObject,
        &LocalIn,
        WantOut ? &LocalOut : 0,
        FALSE);

    if (NT_SUCCESS(Status) && WantOut)
    {
        RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &LocalOut, sizeof(LocalOut));
        Irp->IoStatus.Information = sizeof(LocalOut);
    }
    else
    {
        Irp->IoStatus.Information = 0;
    }

    return Status;
}

static NTSTATUS FspRingIoctlDetach(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    FSP_RING_STATS FinalStats;
    RtlZeroMemory(&FinalStats, sizeof(FinalStats));

    FspRingVolumeDetachInternal(FsvolDeviceObject, 0, TRUE, &FinalStats);

    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(FSP_RING_DETACH_OUT))
    {
        FSP_RING_DETACH_OUT *Out = (FSP_RING_DETACH_OUT *)Irp->AssociatedIrp.SystemBuffer;
        RtlCopyMemory(&Out->Stats, &FinalStats, sizeof(FinalStats));
        Irp->IoStatus.Information = sizeof(*Out);
    }
    else
    {
        Irp->IoStatus.Information = 0;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS FspRingIoctlInvalidateFileCache(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);

    if (0 != Ext->VolumeOwnerProcessId && PsGetCurrentProcessId() != Ext->VolumeOwnerProcessId)
        return STATUS_ACCESS_DENIED;
    if (IrpSp->Parameters.DeviceIoControl.InputBufferLength < sizeof(FSP_INVALIDATE_FILE_CACHE_IN))
        return STATUS_INVALID_PARAMETER;

    FSP_INVALIDATE_FILE_CACHE_IN In;
    RtlCopyMemory(&In, Irp->AssociatedIrp.SystemBuffer, sizeof(In));

    if (0 != In.Reserved0 ||
        0 == In.Flags ||
        0 != (In.Flags & ~FSP_INVALIDATE_VALID_FLAGS))
        return STATUS_INVALID_PARAMETER;

    BOOLEAN AllFiles = 0 != (In.Flags & FSP_INVALIDATE_ALL_FILES);
    if (!AllFiles && 0 == In.UserContext)
        return STATUS_INVALID_PARAMETER;
    if (In.Offset > (UINT64)MAXLONGLONG ||
        (0 != In.Length && In.Length > (UINT64)MAXLONGLONG - In.Offset))
        return STATUS_INVALID_PARAMETER;

    FSP_FILE_NODE **FileNodes = 0;
    ULONG FileNodeCount = 0;
    NTSTATUS Status = FspFileNodeCopyOpenList(FsvolDeviceObject, &FileNodes, &FileNodeCount);
    if (!NT_SUCCESS(Status))
        return Status;

    FSP_INVALIDATE_FILE_CACHE_OUT Out;
    RtlZeroMemory(&Out, sizeof(Out));

    PIRP SavedTopLevelIrp = IoGetTopLevelIrp();
    IoSetTopLevelIrp(0);

    for (ULONG i = 0; i < FileNodeCount; i++)
    {
        FSP_FILE_NODE *FileNode = FileNodes[i];
        if (!AllFiles && FileNode->UserContext != In.UserContext)
            continue;

        Out.MatchedFiles++;

        /* 有界尝试获取排他 Full 锁，防止用户态在同文件回调内错误重入导致永久内核死锁 */
        BOOLEAN Locked = FspFileNodeTryAcquireExclusive(FileNode, Full);
        if (!Locked)
        {
            LARGE_INTEGER ShortDelay;
            ShortDelay.QuadPart = -10000LL; /* 1 ms */
            for (ULONG Try = 0; Try < 500U && !Locked; Try++)
            {
                if (PsIsThreadTerminating(PsGetCurrentThread()))
                    break;
                KeDelayExecutionThread(KernelMode, FALSE, &ShortDelay);
                Locked = FspFileNodeTryAcquireExclusive(FileNode, Full);
            }
            if (!Locked)
            {
                IoSetTopLevelIrp(SavedTopLevelIrp);
                FspFileNodeDeleteList(FileNodes, FileNodeCount);
                Irp->IoStatus.Information = 0;
                return STATUS_DEVICE_BUSY;
            }
        }

        if (0 != (In.Flags & FSP_INVALIDATE_FILE_INFO))
            FspFileNodeInvalidateFileInfo(FileNode);

        if (0 != (In.Flags & FSP_INVALIDATE_DIR_INFO) && FileNode->IsDirectory)
            FspFileNodeInvalidateDirInfo(FileNode);

        if (!FileNode->IsDirectory &&
            0 != (In.Flags & (FSP_INVALIDATE_DATA_FLUSH | FSP_INVALIDATE_DATA_PURGE)))
        {
            BOOLEAN DoPurge = 0 != (In.Flags & FSP_INVALIDATE_DATA_PURGE);
            BOOLEAN DidFlushOrPurge = FALSE;
            NTSTATUS FlushStatus = STATUS_SUCCESS;

            if (DoPurge)
                FspPassthroughInvalidateFileNode(FileNode);

            if (0 != FileNode->NonPaged->SectionObjectPointers.DataSectionObject ||
                0 != FileNode->NonPaged->SectionObjectPointers.SharedCacheMap)
            {
                if (0 == In.Length)
                {
                    FlushStatus = FspFileNodeFlushAndPurgeCache(FileNode, In.Offset, 0, DoPurge);
                    DidFlushOrPurge = NT_SUCCESS(FlushStatus);
                }
                else
                {
                    UINT64 CurOff = In.Offset;
                    UINT64 Remain = In.Length;
                    while (0 < Remain)
                    {
                        ULONG Chunk = (Remain > 0x40000000ULL) ? 0x40000000UL : (ULONG)Remain;
                        FlushStatus = FspFileNodeFlushAndPurgeCache(FileNode, CurOff, Chunk, DoPurge);
                        if (!NT_SUCCESS(FlushStatus))
                            break;
                        CurOff += Chunk;
                        Remain -= Chunk;
                    }
                    DidFlushOrPurge = NT_SUCCESS(FlushStatus);
                }

                if (DoPurge && NT_SUCCESS(FlushStatus) &&
                    0 == FileNode->NonPaged->SectionObjectPointers.SharedCacheMap &&
                    0 == FileNode->NonPaged->SectionObjectPointers.ImageSectionObject &&
                    !MmDoesFileHaveUserWritableReferences(&FileNode->NonPaged->SectionObjectPointers))
                {
                    if (MmForceSectionClosed(&FileNode->NonPaged->SectionObjectPointers, FALSE))
                        FileNode->StandbySkipDataSection = 0;
                }
            }

            if (DidFlushOrPurge)
            {
                Out.FlushedFiles++;
                if (DoPurge)
                    Out.PurgedFiles++;
            }
        }

        FspFileNodeRelease(FileNode, Full);

        Out.InvalidatedFiles++;
        InterlockedIncrement64(&Ext->DiagInvalidatedFiles);
    }

    IoSetTopLevelIrp(SavedTopLevelIrp);
    FspFileNodeDeleteList(FileNodes, FileNodeCount);

    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(Out))
    {
        RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &Out, sizeof(Out));
        Irp->IoStatus.Information = sizeof(Out);
    }
    else
    {
        Irp->IoStatus.Information = 0;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS FspRingIoctlVolDiagSnapshot(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(FSP_VOL_DIAG_SNAPSHOT))
        return STATUS_BUFFER_TOO_SMALL;

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    FSP_VOL_DIAG_SNAPSHOT *Snap = (FSP_VOL_DIAG_SNAPSHOT *)Irp->AssociatedIrp.SystemBuffer;
    RtlZeroMemory(Snap, sizeof(*Snap));

    Snap->Version = FSP_VOL_DIAG_SNAPSHOT_VERSION;
    Snap->Size = (UINT32)sizeof(*Snap);
    FspIopGetLookasideStats(&Snap->RequestLookasideHits, &Snap->RequestLookasideMisses);
    FspFastIoGetLookasideStats(&Snap->FastIoLookasideHits, &Snap->FastIoLookasideMisses);
    {
        UINT64 CwHits = 0;
        UINT64 ZmHits = 0;
        UINT64 ZmFallbacks = 0;
        for (UINT32 i = 0; i < 8U; i++)
        {
            CwHits += (UINT64)InterlockedCompareExchange64(&Ext->DiagCpuSlots[i].ConcurrentWriteHits, 0, 0);
            ZmHits += (UINT64)InterlockedCompareExchange64(&Ext->DiagCpuSlots[i].ZeroMdlWriteHits, 0, 0);
            ZmFallbacks += (UINT64)InterlockedCompareExchange64(&Ext->DiagCpuSlots[i].ZeroMdlWriteFallbacks, 0, 0);
        }
        Snap->ConcurrentWriteHits = CwHits;
        Snap->ZeroMdlWriteHits = ZmHits;
        Snap->ZeroMdlWriteFallbacks = ZmFallbacks;
    }
    Snap->ConcurrentWriteExclusiveFallbacks =
        (UINT64)InterlockedCompareExchange64(&Ext->DiagConcurrentWriteExclusiveFallbacks, 0, 0);
    Snap->StandbyEvicted =
        (UINT64)InterlockedCompareExchange64(&Ext->DiagStandbyEvicted, 0, 0);
    Snap->StandbySkipped =
        (UINT64)InterlockedCompareExchange64(&Ext->DiagStandbySkipped, 0, 0);
    Snap->InvalidatedFiles =
        (UINT64)InterlockedCompareExchange64(&Ext->DiagInvalidatedFiles, 0, 0);
    Snap->FsctlForwarded =
        (UINT64)InterlockedCompareExchange64(&Ext->DiagFsctlForwarded, 0, 0);

    FspRingSnapshotVolumeStats(
        FsvolDeviceObject,
        &Snap->RingAttached,
        &Snap->RingKernelState,
        &Snap->RingStats);
    Snap->AsyncInflightPeak = Snap->RingStats.AsyncInflightPeak;

    Irp->IoStatus.Information = sizeof(*Snap);
    return STATUS_SUCCESS;
}

NTSTATUS FspRingDeviceControl(
    PDEVICE_OBJECT FsctlDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    UNREFERENCED_PARAMETER(FsctlDeviceObject);

    PDEVICE_OBJECT FsvolDeviceObject = IrpSp->FileObject->FsContext2;
    ULONG IoControlCode = IrpSp->Parameters.DeviceIoControl.IoControlCode;

    switch (IoControlCode)
    {
    case FSP_IOCTL_RING_QUERY_CAPS:
        return FspRingIoctlQueryCaps(Irp, IrpSp);
    case FSP_IOCTL_RING_ATTACH:
        if (0 == FsvolDeviceObject)
            return STATUS_INVALID_DEVICE_REQUEST;
        return FspRingIoctlAttach(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_RING_DOORBELL:
        if (0 == FsvolDeviceObject)
            return STATUS_INVALID_DEVICE_REQUEST;
        return FspRingIoctlDoorbell(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_RING_DETACH:
        if (0 == FsvolDeviceObject)
            return STATUS_INVALID_DEVICE_REQUEST;
        return FspRingIoctlDetach(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_INVALIDATE_FILE_CACHE:
        if (0 == FsvolDeviceObject)
            return STATUS_INVALID_DEVICE_REQUEST;
        return FspRingIoctlInvalidateFileCache(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_VOL_DIAG_SNAPSHOT:
        if (0 == FsvolDeviceObject)
            return STATUS_INVALID_DEVICE_REQUEST;
        return FspRingIoctlVolDiagSnapshot(FsvolDeviceObject, Irp, IrpSp);
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}
