/**
 * @file sys/ring.c
 *
 * [长期有效] FSP-Ring v1.2 内核态共享内存多队列 SPSC + FastIo 2 跳内联完成传输实现（批次 2C）。
 *
 * 硬不变式摘要：
 *   - RING-01: 内核私有 FSP_RING_SESSION / FSP_RING_QUEUE 保存权威元数据与 PublishedSqTail；
 *              CQE 批量单次快照复制到内核栈后逐字段校验（含 Epoch/QueueId/Gen/Slot/保留位），绝不 Double-Fetch。
 *   - RING-02: StateAndGen 单字原子 CAS + CANCELING 独占过渡态 + 代际绑定 CqeReturnedGen 保障 IRP 唯一终结
 *              与 DataSlot 安全归还。
 *   - RING-03: 单一驱动自有 Section + 锁定 MDL (MdlMappingNoExecute, PAGE_READWRITE)；
 *              卷级每核 Cache-Aware Rundown (PublishRundown + DoorbellRundown) 替代热路径全局自旋锁；
 *              轻量 ProcessWatchdog 线程零热路径开销监测 OwnerProcess 终止与 FAULTED，支持重复句柄强杀毫秒级回收。
 *   - RING-04: 每队列 1:1 独立 SPSC（独立 5-CL 环头、Sq/Cq、Small/Large 槽池、SqLock/CqLock/PoolLock/BackpressureCsq/
 *              UserWakeEvent 与热路径计数器），配合 FastIo 同步内联 CQ 收割 + 合并 WAIT_SQ 消除第 3 跳与 IRP 分配。
 *   - RING-08: 仅路由 Read / Write (<= 1 MiB) / QueryInformation；其余与未附着时零开销走既有 IOQ。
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
#define FSP_RING_ENTRY_CANCELING            4U /* 取消独占过渡态：摘取并唯一终结 IRP，禁止并发归槽（RINGPOC-02） */
#define FSP_RING_ENTRY_CANCELED_WAIT_CQE    5U /* 已终结 IRP，仅保留 DataSlot 等待匹配迟到 CQE 归还 */

#define FSP_RING_CQ_DRAIN_BATCH             8U /* 单批在 CqLock 下弹出 8 * 128 B = 1 KiB 至内核栈，锁外 PASSIVE 完成 */

typedef struct _FSP_RING_INFLIGHT_ENTRY
{
    volatile LONG StateAndGen;
    volatile LONG CqeReturnedGen; /* 仅当等于当前代际 Generation 时才表示本次取消窗口内已收到匹配 CQE */
    UINT32 SlotIndex;
    UINT32 Generation;
    UINT32 ExpectedKind;
    UINT32 ExpectedLength;
    UINT32 DataSlotId;
    UINT32 DataSlotKind;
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

    /* 共享区本队列内核指针（指向锁定非分页系统映射） */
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

    /* 本队列独立 O(1) 资源池（Inflight / SmallSlot / LargeSlot） */
    KSPIN_LOCK PoolLock;
    FSP_RING_INFLIGHT_ENTRY *Inflight;
    UINT32 *FreeInflightStack;
    UINT32 FreeInflightTop;
    UINT32 *FreeSmallStack;
    UINT32 FreeSmallTop;
    UINT32 *FreeLargeStack;
    UINT32 FreeLargeTop;

    /* 本队列独立可取消回压队列 */
    KSPIN_LOCK BackpressureLock;
    LIST_ENTRY BackpressureList;
    IO_CSQ BackpressureCsq;
    volatile LONG BackpressureCount;
    BOOLEAN BackpressureStopped;

    /* 本队列独立唤醒/停机事件对象 */
    PKEVENT UserWakeEvent;
    KEVENT StopWaitEvent;
    volatile LONG WaitSqActive;
    volatile LONG SlotReleaseSeq;
    BOOLEAN Initialized;

    /* 本队列独立热路径可观测计数器（避免跨队列 Cache Line False Sharing） */
    volatile LONG64 RingRequestsRouted;
    volatile LONG64 ReadRequestsRouted;
    volatile LONG64 WriteRequestsRouted;
    volatile LONG64 QueryInfoRequestsRouted;
    volatile LONG64 RingCompletions;
    volatile LONG64 RingCancelled;
    volatile LONG64 DoorbellCalls;
    volatile LONG64 FastIoDoorbellCalls;
    volatile LONG64 SlotExhausted;
    volatile LONG64 StaleCqeDropped;
    volatile LONG64 InvalidCqeDropped;
    volatile LONG64 UserWakeupsSignaled;
    volatile LONG64 KernelWakeupsSignaled;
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

    /* 预分配嵌入式异步清理工作项（RINGPOC-04，进程死亡路径零动态分配） */
    WORK_QUEUE_ITEM AsyncCleanupWorkItem;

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
    UINT32 MaxInflight;
    UINT64 QueueStride;
    UINT64 HeaderOffset;
    UINT64 StatsOffset;
    UINT64 SqOffset;
    UINT64 CqOffset;
    UINT64 SmallSlotsOffset;
    UINT64 LargeSlotsOffset;

    /* 全局只读统计镜像指针（Queue 0 Page 0）与非队列级回退计数 */
    FSP_RING_STATS *SharedStats;
    volatile LONG64 FallbackCount;

    /* 轻量级守护进程存活/故障看门狗线程（热路径零唤醒） */
    KEVENT WatchdogStopEvent;
    KEVENT FaultedEvent;
    PETHREAD WatchdogThreadObject;

    /* 独立多队列数组 [0..QueueCount-1]（显式对齐至 64 B） */
    PVOID QueuesRaw;
    FSP_RING_QUEUE *Queues;
} FSP_RING_SESSION;

static VOID FspRingVolumeDetachInternal(
    PDEVICE_OBJECT FsvolDeviceObject,
    PVOID TargetSession,
    BOOLEAN CancelIrps,
    FSP_RING_STATS *OutFinalStats);

static VOID FspRingAsyncCleanupWork(PVOID Context);
static ULONG FspRingPumpBackpressure(FSP_RING_SESSION *Session, FSP_RING_QUEUE *Queue);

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
        }
        FspFree(Session->QueuesRaw);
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

static VOID FspRingWakeUserIfNeeded(FSP_RING_QUEUE *Queue, BOOLEAN Force)
{
    if (0 == Queue->Header || 0 == Queue->UserWakeEvent)
        return;

    KeMemoryBarrier();
    if (Force || 0 != ReadAcquire(&Queue->Header->UserNeedsWakeup))
    {
        if (Force || 0 != InterlockedExchange(&Queue->Header->UserNeedsWakeup, 0))
        {
            InterlockedIncrement64(&Queue->UserWakeupsSignaled);
            KeSetEvent(Queue->UserWakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }
}

static VOID FspRingWakeAllQueuesForStop(FSP_RING_SESSION *Session)
{
    if (0 == Session->Queues)
        return;

    for (UINT32 q = 0; q < Session->QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        if (!Q->Initialized)
            continue;
        KeSetEvent(&Q->StopWaitEvent, IO_NO_INCREMENT, FALSE);
        FspRingWakeUserIfNeeded(Q, TRUE);
    }
}

/* 统一排空序（RING2C-03）：先停全局发布 -> 同步全队列 SqLock 栅栏 -> 再对外暴露 DRAINING 并唤醒全部队列 */
static VOID FspRingBeginDrainAllQueues(FSP_RING_SESSION *Session)
{
    InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
    if (0 == Session->Queues)
        return;

    for (UINT32 q = 0; q < Session->QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        if (!Q->Initialized)
            continue;
        KIRQL Irql;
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
        KeSetEvent(&Q->StopWaitEvent, IO_NO_INCREMENT, FALSE);
        FspRingWakeUserIfNeeded(Q, TRUE);
    }
}

/* 将会话置入有界故障态并唤醒所有用户泵与看门狗（可安全在 <= DISPATCH_LEVEL 调用） */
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
            KeSetEvent(&Q->StopWaitEvent, IO_NO_INCREMENT, FALSE);
            if (0 != Q->UserWakeEvent)
                KeSetEvent(Q->UserWakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }
    KeSetEvent(&Session->FaultedEvent, IO_NO_INCREMENT, FALSE);
}

/* 校验单次快照 LocalCqe 全部基础与操作体保留字段为 0（RINGPOC-05） */
static BOOLEAN FspRingValidateCqeLayout(const FSP_RING_CQE *Cqe)
{
    if (0 != Cqe->Reserved0 ||
        0 != (Cqe->Flags & ~FSP_RING_CQE_FLAG_HAS_FILE_INFO))
        return FALSE;

    if (FspFsctlTransactReadKind == Cqe->Kind)
    {
        for (UINT32 i = 0; i < 12; i++)
            if (0 != Cqe->Op.Read.Reserved[i])
                return FALSE;
        return TRUE;
    }
    if (FspFsctlTransactWriteKind == Cqe->Kind)
    {
        for (UINT32 i = 0; i < 3; i++)
            if (0 != Cqe->Op.Write.Reserved[i])
                return FALSE;
        return TRUE;
    }
    if (FspFsctlTransactQueryInformationKind == Cqe->Kind)
    {
        for (UINT32 i = 0; i < 3; i++)
            if (0 != Cqe->Op.QueryInformation.Reserved[i])
                return FALSE;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN FspRingIsPowerOfTwo(UINT32 Value)
{
    return 0 != Value && 0 == (Value & (Value - 1));
}

static VOID FspRingSnapshotStats(FSP_RING_SESSION *Session, FSP_RING_STATS *OutStats)
{
    RtlZeroMemory(OutStats, sizeof(*OutStats));
    OutStats->FallbackCount = (UINT64)InterlockedCompareExchange64(&Session->FallbackCount, 0, 0);
    OutStats->QueueCount = Session->QueueCount;

    if (0 == Session->Queues)
        return;

    for (UINT32 q = 0; q < Session->QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        KIRQL Irql;
        UINT32 SmallInUse;
        UINT32 LargeInUse;

        KeAcquireSpinLock(&Q->PoolLock, &Irql);
        SmallInUse = Session->SmallSlotCount - Q->FreeSmallTop;
        LargeInUse = Session->LargeSlotCount - Q->FreeLargeTop;
        KeReleaseSpinLock(&Q->PoolLock, Irql);

        UINT64 qRouted = (UINT64)InterlockedCompareExchange64(&Q->RingRequestsRouted, 0, 0);
        if (q < FSP_RING_MAX_QUEUES)
            OutStats->QueueRouted[q] = qRouted;

        OutStats->RingRequestsRouted += qRouted;
        OutStats->ReadRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->ReadRequestsRouted, 0, 0);
        OutStats->WriteRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->WriteRequestsRouted, 0, 0);
        OutStats->QueryInfoRequestsRouted += (UINT64)InterlockedCompareExchange64(&Q->QueryInfoRequestsRouted, 0, 0);
        OutStats->RingCompletions += (UINT64)InterlockedCompareExchange64(&Q->RingCompletions, 0, 0);
        OutStats->RingCancelled += (UINT64)InterlockedCompareExchange64(&Q->RingCancelled, 0, 0);
        OutStats->DoorbellCalls += (UINT64)InterlockedCompareExchange64(&Q->DoorbellCalls, 0, 0);
        OutStats->FastIoDoorbellCalls += (UINT64)InterlockedCompareExchange64(&Q->FastIoDoorbellCalls, 0, 0);
        OutStats->SlotExhausted += (UINT64)InterlockedCompareExchange64(&Q->SlotExhausted, 0, 0);
        OutStats->StaleCqeDropped += (UINT64)InterlockedCompareExchange64(&Q->StaleCqeDropped, 0, 0);
        OutStats->InvalidCqeDropped += (UINT64)InterlockedCompareExchange64(&Q->InvalidCqeDropped, 0, 0);
        OutStats->UserWakeupsSignaled += (UINT64)InterlockedCompareExchange64(&Q->UserWakeupsSignaled, 0, 0);
        OutStats->KernelWakeupsSignaled += (UINT64)InterlockedCompareExchange64(&Q->KernelWakeupsSignaled, 0, 0);
        OutStats->ActiveInflight += (UINT32)InterlockedCompareExchange(&Q->ActiveInflight, 0, 0);
        OutStats->SmallSlotsInUse += SmallInUse;
        OutStats->LargeSlotsInUse += LargeInUse;
    }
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

/* ==================== 每队列 Backpressure IoCsq 回调 ==================== */

static NTSTATUS FspRingBpInsertIrpEx(PIO_CSQ Csq, PIRP Irp, PVOID InsertContext)
{
    FSP_RING_QUEUE *Queue = CONTAINING_RECORD(Csq, FSP_RING_QUEUE, BackpressureCsq);
    UNREFERENCED_PARAMETER(InsertContext);

    if (Queue->BackpressureStopped)
        return STATUS_CANCELLED;

    InsertTailList(&Queue->BackpressureList, &Irp->Tail.Overlay.ListEntry);
    InterlockedIncrement(&Queue->BackpressureCount);
    return STATUS_SUCCESS;
}

static VOID FspRingBpRemoveIrp(PIO_CSQ Csq, PIRP Irp)
{
    FSP_RING_QUEUE *Queue = CONTAINING_RECORD(Csq, FSP_RING_QUEUE, BackpressureCsq);
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
    InterlockedDecrement(&Queue->BackpressureCount);
}

static PIRP FspRingBpPeekNextIrp(PIO_CSQ Csq, PIRP Irp, PVOID PeekContext)
{
    FSP_RING_QUEUE *Queue = CONTAINING_RECORD(Csq, FSP_RING_QUEUE, BackpressureCsq);
    PLIST_ENTRY Head = &Queue->BackpressureList;
    PLIST_ENTRY Entry = (0 == Irp) ? Head->Flink : Irp->Tail.Overlay.ListEntry.Flink;
    UNREFERENCED_PARAMETER(PeekContext);

    if (Entry == Head)
        return 0;
    return CONTAINING_RECORD(Entry, IRP, Tail.Overlay.ListEntry);
}

_IRQL_raises_(DISPATCH_LEVEL)
static VOID FspRingBpAcquireLock(PIO_CSQ Csq, _At_(*PIrql, _IRQL_saves_) PKIRQL PIrql)
{
    FSP_RING_QUEUE *Queue = CONTAINING_RECORD(Csq, FSP_RING_QUEUE, BackpressureCsq);
    KeAcquireSpinLock(&Queue->BackpressureLock, PIrql);
}

_IRQL_requires_(DISPATCH_LEVEL)
static VOID FspRingBpReleaseLock(PIO_CSQ Csq, _IRQL_restores_ KIRQL Irql)
{
    FSP_RING_QUEUE *Queue = CONTAINING_RECORD(Csq, FSP_RING_QUEUE, BackpressureCsq);
    KeReleaseSpinLock(&Queue->BackpressureLock, Irql);
}

static VOID FspRingBpCompleteCanceledIrp(PIO_CSQ Csq, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Csq);
    FspIopCompleteCanceledIrp(Irp);
}

/* ==================== 每队列独立资源池：一次性预留与释放 (RING-02) ==================== */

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

    EntryIdx = Queue->FreeInflightStack[--Queue->FreeInflightTop];
    Entry = &Queue->Inflight[EntryIdx];
    Entry->Generation = (Entry->Generation + 1U) & 0xFFFFFFU;
    if (0 == Entry->Generation)
        Entry->Generation = 1U;
    Entry->ExpectedKind = Kind;
    Entry->ExpectedLength = Length;
    Entry->DataSlotId = DataSlotId;
    Entry->DataSlotKind = SlotKind;
    Entry->DataOffset = DataOffset;
    Entry->RequestId = FspRingMakeRequestId(Session->Epoch, Queue->QueueId, Entry->Generation, EntryIdx);
    Entry->Irp = 0;
    InterlockedExchange(&Entry->CqeReturnedGen, 0);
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
    UINT32 SlotIndex = Entry->SlotIndex;
    UINT32 Gen = Entry->Generation;

    Entry->Irp = 0;
    Entry->DataSlotId = FSP_RING_SLOT_NONE;
    Entry->DataSlotKind = FSP_RING_SLOT_KIND_NONE;
    Entry->DataOffset = 0;
    Entry->ExpectedKind = 0;
    Entry->ExpectedLength = 0;
    InterlockedExchange(&Entry->CqeReturnedGen, 0);

    KeAcquireSpinLock(&Queue->PoolLock, &Irql);

    InterlockedExchange(&Entry->StateAndGen, FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_FREE, Gen));
    if (FSP_RING_SLOT_KIND_SMALL == DataSlotKind && DataSlotId < Session->SmallSlotCount)
        Queue->FreeSmallStack[Queue->FreeSmallTop++] = DataSlotId;
    else if (FSP_RING_SLOT_KIND_LARGE == DataSlotKind && DataSlotId < Session->LargeSlotCount)
        Queue->FreeLargeStack[Queue->FreeLargeTop++] = DataSlotId;

    Queue->FreeInflightStack[Queue->FreeInflightTop++] = SlotIndex;

    KeReleaseSpinLock(&Queue->PoolLock, Irql);

    /* 递增槽位释放进度序号，供回压泵在 pop/re-insert 竞争窗口精确复检（RING2C-05） */
    InterlockedIncrement(&Queue->SlotReleaseSeq);
}

/* ==================== SQ 发布核心 (RING-02 / RING-04) ==================== */

static NTSTATUS FspRingPublishIrpInternal(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    PIRP Irp,
    FSP_FSCTL_TRANSACT_REQ *Request,
    BOOLEAN AlreadyPending)
{
    UINT32 Kind = Request->Kind;
    UINT32 Length = 0;
    FSP_RING_INFLIGHT_ENTRY *Entry = 0;
    FSP_RING_SQE LocalSqe;
    KIRQL Irql;

    if (FspFsctlTransactReadKind == Kind)
        Length = Request->Req.Read.Length;
    else if (FspFsctlTransactWriteKind == Kind)
        Length = Request->Req.Write.Length;

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
        return STATUS_CANCELLED;

    if (Irp->Cancel)
        return STATUS_CANCELLED;

    if (!FspRingReserveEntryAndSlot(Session, Queue, Kind, Length, &Entry))
        return STATUS_RETRY;

    /* 写请求：在无锁 PASSIVE 级别把客户 MDL 数据拷入本队列锁定共享数据槽 */
    if (FspFsctlTransactWriteKind == Kind && 0 < Length)
    {
        if (Irp->Cancel)
        {
            FspRingReleaseEntryAndSlot(Session, Queue, Entry);
            return STATUS_CANCELLED;
        }
        PVOID SystemAddress = MmGetSystemAddressForMdlSafe(
            Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
        if (0 == SystemAddress)
        {
            FspRingReleaseEntryAndSlot(Session, Queue, Entry);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory((PUINT8)Session->KernelViewBase + Entry->DataOffset, SystemAddress, Length);
    }

    /* 构造栈上 128 B SQE（整块清零杜绝内核栈信息泄露） */
    RtlZeroMemory(&LocalSqe, sizeof(LocalSqe));
    LocalSqe.RequestId = Entry->RequestId;
    LocalSqe.Kind = Kind;
    if (BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
        LocalSqe.Flags |= FSP_RING_SQE_FLAG_PAGING_IO;

    if (FspFsctlTransactReadKind == Kind)
    {
        LocalSqe.UserContext = Request->Req.Read.UserContext;
        LocalSqe.UserContext2 = Request->Req.Read.UserContext2;
        LocalSqe.Op.Read.Offset = Request->Req.Read.Offset;
        LocalSqe.Op.Read.Length = Length;
        LocalSqe.Op.Read.Key = Request->Req.Read.Key;
        LocalSqe.Op.Read.DataSlotId = Entry->DataSlotId;
        LocalSqe.Op.Read.DataSlotKind = Entry->DataSlotKind;
        LocalSqe.Op.Read.DataOffset = Entry->DataOffset;
    }
    else if (FspFsctlTransactWriteKind == Kind)
    {
        LocalSqe.UserContext = Request->Req.Write.UserContext;
        LocalSqe.UserContext2 = Request->Req.Write.UserContext2;
        LocalSqe.Op.Write.Offset = Request->Req.Write.Offset;
        LocalSqe.Op.Write.Length = Length;
        LocalSqe.Op.Write.Key = Request->Req.Write.Key;
        LocalSqe.Op.Write.DataSlotId = Entry->DataSlotId;
        LocalSqe.Op.Write.DataSlotKind = Entry->DataSlotKind;
        LocalSqe.Op.Write.DataOffset = Entry->DataOffset;
        LocalSqe.Op.Write.ConstrainedIo = Request->Req.Write.ConstrainedIo;
        if ((UINT64)-1LL == Request->Req.Write.Offset)
            LocalSqe.Flags |= FSP_RING_SQE_FLAG_WRITE_EOF;
        if (Request->Req.Write.ConstrainedIo)
            LocalSqe.Flags |= FSP_RING_SQE_FLAG_CONSTRAINED;
    }
    else /* FspFsctlTransactQueryInformationKind */
    {
        LocalSqe.UserContext = Request->Req.QueryInformation.UserContext;
        LocalSqe.UserContext2 = Request->Req.QueryInformation.UserContext2;
    }

    /* 每队列短自旋锁串行化 SQ 写入与 SqHead 单调防倒退校验 */
    KeAcquireSpinLock(&Queue->SqLock, &Irql);

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) || Irp->Cancel)
    {
        KeReleaseSpinLock(&Queue->SqLock, Irql);
        FspRingReleaseEntryAndSlot(Session, Queue, Entry);
        return STATUS_CANCELLED;
    }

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
        FspRingReleaseEntryAndSlot(Session, Queue, Entry);
        return STATUS_CANCELLED;
    }

    UINT32 sqUsed = Queue->LocalSqTail - Queue->LastSeenSqHead;
    if (sqUsed >= Session->SqCapacity)
    {
        KeReleaseSpinLock(&Queue->SqLock, Irql);
        FspRingReleaseEntryAndSlot(Session, Queue, Entry);
        return STATUS_RETRY;
    }

    if (!AlreadyPending)
        IoMarkIrpPending(Irp);

    Entry->Irp = Irp;
    InterlockedIncrement(&Queue->ActiveInflight);
    InterlockedExchange(&Entry->StateAndGen,
        FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_INFLIGHT, Entry->Generation));

    UINT32 sqIdx = Queue->LocalSqTail & Session->SqMask;
    RtlCopyMemory(&Queue->SqEntries[sqIdx], &LocalSqe, sizeof(LocalSqe));

    Queue->LocalSqTail++;
    WriteRelease(&Queue->PublishedSqTail, (LONG)Queue->LocalSqTail);
    WriteRelease(&Queue->Header->SqTail, (LONG)Queue->LocalSqTail);

    KeReleaseSpinLock(&Queue->SqLock, Irql);

    InterlockedIncrement64(&Queue->RingRequestsRouted);
    if (FspFsctlTransactReadKind == Kind)
        InterlockedIncrement64(&Queue->ReadRequestsRouted);
    else if (FspFsctlTransactWriteKind == Kind)
        InterlockedIncrement64(&Queue->WriteRequestsRouted);
    else
        InterlockedIncrement64(&Queue->QueryInfoRequestsRouted);

    FspRingWakeUserIfNeeded(Queue, FALSE);
    return STATUS_SUCCESS;
}

/* 智能多队列选择（2C 收口调优）：
 * - 大块载荷 (> 64 KiB)：直接向空闲队列展开，最大化多核并行带宽（如 1 MiB 顺序读 +122%）；
 * - 小中块载荷 (<= 64 KiB)：优先复用已唤醒且负载 < HotBatchTarget 的热队列避免每 I/O 跨核 KeSetEvent 风暴，
 *   超过批阈值后自动溢出至空闲/最轻队列实现多核并行扩展；QD1/轻载保持核本地粘滞。 */
static UINT32 FspRingSelectQueue(FSP_RING_SESSION *Session, PIRP Irp, UINT32 Length)
{
    UINT32 QCount = Session->QueueCount;
    if (1U == QCount)
        return 0U;

    UINT32 Preferred = KeGetCurrentProcessorNumberEx(0) % QCount;
    FSP_RING_QUEUE *PrefQ = &Session->Queues[Preferred];
    UINT32 PrefLoad = (UINT32)ReadAcquire(&PrefQ->ActiveInflight) +
                      (UINT32)ReadAcquire(&PrefQ->BackpressureCount);

    if (Length > FSP_RING_SMALL_SLOT_SIZE)
    {
        if (0 == PrefLoad)
            return Preferred;
        UINT32 Start = (Preferred + 1U + (UINT32)(((UINT_PTR)Irp >> 6) % QCount)) % QCount;
        UINT32 Best = Preferred;
        UINT32 BestLoad = PrefLoad;
        for (UINT32 i = 0; i < QCount; i++)
        {
            UINT32 q = (Start + i) % QCount;
            FSP_RING_QUEUE *Cand = &Session->Queues[q];
            UINT32 Load = (UINT32)ReadAcquire(&Cand->ActiveInflight) +
                          (UINT32)ReadAcquire(&Cand->BackpressureCount);
            if (0 == Load)
                return q;
            if (Load < BestLoad)
            {
                BestLoad = Load;
                Best = q;
            }
        }
        return Best;
    }

    const UINT32 HotBatchTarget = 2U;

    if (PrefLoad < HotBatchTarget && 0 == ReadAcquire(&PrefQ->Header->UserNeedsWakeup))
        return Preferred;

    UINT32 AwakeBest = FSP_RING_QUEUE_ALL;
    UINT32 AwakeBestLoad = HotBatchTarget;
    UINT32 IdleBest = FSP_RING_QUEUE_ALL;
    UINT32 LeastIdx = Preferred;
    UINT32 LeastLoad = PrefLoad;
    UINT32 Start = (Preferred + (UINT32)(((UINT_PTR)Irp >> 6) % QCount)) % QCount;

    for (UINT32 i = 0; i < QCount; i++)
    {
        UINT32 q = (Start + i) % QCount;
        FSP_RING_QUEUE *Cand = &Session->Queues[q];
        UINT32 Load = (UINT32)ReadAcquire(&Cand->ActiveInflight) +
                      (UINT32)ReadAcquire(&Cand->BackpressureCount);
        if (Load < LeastLoad)
        {
            LeastLoad = Load;
            LeastIdx = q;
        }
        if (0 == Load && FSP_RING_QUEUE_ALL == IdleBest)
            IdleBest = q;
        if (Load < AwakeBestLoad && 0 == ReadAcquire(&Cand->Header->UserNeedsWakeup))
        {
            AwakeBestLoad = Load;
            AwakeBest = q;
        }
    }

    if (FSP_RING_QUEUE_ALL != AwakeBest)
        return AwakeBest;
    if (0 == PrefLoad)
        return Preferred;
    if (FSP_RING_QUEUE_ALL != IdleBest)
        return IdleBest;
    return LeastIdx;
}

/* ==================== 热路径切入点（由 driver.h & wq.c 调用） ==================== */

BOOLEAN FspRingTryPostIrp(
    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension,
    PIRP Irp,
    BOOLEAN BestEffort,
    NTSTATUS *PResult)
{
    UNREFERENCED_PARAMETER(BestEffort);

    FSP_RING_SESSION *Session = FspRingAcquirePublishRef(FsvolDeviceExtension);
    if (0 == Session)
        return FALSE;

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
    {
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
    BOOLEAN Eligible = FALSE;
    UINT32 ReqLength = 0;
    if (0 != Request)
    {
        switch (Request->Kind)
        {
        case FspFsctlTransactReadKind:
            if (Request->Req.Read.Length <= FSP_RING_MAX_PAYLOAD_SIZE &&
                (0 == Request->Req.Read.Length || 0 != Irp->MdlAddress))
            {
                Eligible = TRUE;
                ReqLength = Request->Req.Read.Length;
            }
            break;
        case FspFsctlTransactWriteKind:
            if (Request->Req.Write.Length <= FSP_RING_MAX_PAYLOAD_SIZE &&
                (0 == Request->Req.Write.Length || 0 != Irp->MdlAddress))
            {
                Eligible = TRUE;
                ReqLength = Request->Req.Write.Length;
            }
            break;
        case FspFsctlTransactQueryInformationKind:
            Eligible = TRUE;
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

    UINT32 QCount = Session->QueueCount;
    UINT32 PrimaryIdx = FspRingSelectQueue(Session, Irp, ReqLength);
    NTSTATUS Status = STATUS_RETRY;

    /* 优先尝试主选队列；若满且多队列，顺延探测其余队列避免假背压 */
    for (UINT32 step = 0; step < QCount; step++)
    {
        UINT32 q = (PrimaryIdx + step) % QCount;
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        if (0 != ReadAcquire(&Q->BackpressureCount))
            continue;

        Status = FspRingPublishIrpInternal(Session, Q, Irp, Request, FALSE);
        if (STATUS_RETRY != Status)
            break;
    }

    if (STATUS_SUCCESS == Status)
    {
        if (0 != PResult)
            *PResult = STATUS_PENDING;
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return TRUE;
    }

    if (STATUS_RETRY == Status)
    {
        FSP_RING_QUEUE *BpQ = &Session->Queues[PrimaryIdx];
        InterlockedIncrement64(&BpQ->SlotExhausted);

        NTSTATUS BpStatus = IoCsqInsertIrpEx(&BpQ->BackpressureCsq, Irp, 0, 0);
        if (NT_SUCCESS(BpStatus))
        {
            /* 闭合入队与用户泵睡眠竞争：屏障后立刻尝试泵一次并唤醒目标队列 */
            KeMemoryBarrier();
            (VOID)FspRingPumpBackpressure(Session, BpQ);
            FspRingWakeUserIfNeeded(BpQ, FALSE);

            if (0 != PResult)
                *PResult = STATUS_PENDING;
            FspRingReleasePublishRef(FsvolDeviceExtension);
            return TRUE;
        }

        FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    if (STATUS_CANCELLED == Status)
    {
        FspRingReleasePublishRef(FsvolDeviceExtension);
        return FALSE;
    }

    FspRingReleasePublishRef(FsvolDeviceExtension);
    if (0 != PResult)
        *PResult = Status;
    FspIopCompleteIrp(Irp, Status);
    return TRUE;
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
        UINT64 OriginalFileSize = FileNode->Header.FileSize.QuadPart;

        FspFileNodeSetFileInfo(FileNode, FileObject, &LocalCqe->Op.Write.FileInfo, TRUE);

        if (OriginalFileSize != LocalCqe->Op.Write.FileInfo.FileSize)
            FspFileNodeNotifyChange(FileNode, FILE_NOTIFY_CHANGE_SIZE, FILE_ACTION_MODIFIED, FALSE);

        if (SynchronousIo && !PagingIo)
            FileObject->CurrentByteOffset.QuadPart = WriteToEndOfFile ?
                LocalCqe->Op.Write.FileInfo.FileSize :
                WriteOffset.QuadPart + Bytes;

        if (!PagingIo)
            SetFlag(FileObject->Flags, FO_FILE_MODIFIED);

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

/* 短自旋锁批量弹出 CQ 快照至内核栈，释锁后在 PASSIVE_LEVEL 完成全部 IRP（零持锁 IoCompleteRequest） */
static ULONG FspRingDrainCqOnce(FSP_RING_SESSION *Session, FSP_RING_QUEUE *Queue)
{
    ULONG TotalProcessed = 0;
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

        for (UINT32 i = 0; i < BatchCount; i++)
        {
            const FSP_RING_CQE *LocalCqe = &LocalBatch[i];
            TotalProcessed++;

            if (!FspRingValidateCqeLayout(LocalCqe))
            {
                InterlockedIncrement64(&Queue->InvalidCqeDropped);
                continue;
            }

            UINT32 cqeEpoch = FspRingRequestIdEpoch(LocalCqe->RequestId);
            UINT32 cqeQueue = FspRingRequestIdQueue(LocalCqe->RequestId);
            UINT32 cqeGen = FspRingRequestIdGeneration(LocalCqe->RequestId);
            UINT32 slotIdx = FspRingRequestIdSlot(LocalCqe->RequestId);

            if (cqeEpoch != Session->Epoch ||
                cqeQueue != Queue->QueueId ||
                0 == cqeGen ||
                slotIdx >= Session->MaxInflight)
            {
                InterlockedIncrement64(&Queue->InvalidCqeDropped);
                continue;
            }

            FSP_RING_INFLIGHT_ENTRY *Entry = &Queue->Inflight[slotIdx];
            LONG expectedSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_INFLIGHT, cqeGen);
            LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, cqeGen);

            LONG prevSg = InterlockedCompareExchange(&Entry->StateAndGen, completingSg, expectedSg);
            if (prevSg != expectedSg)
            {
                LONG cancelingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING, cqeGen);
                LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, cqeGen);

                if (prevSg == cancelingSg)
                {
                    if (LocalCqe->Kind != Entry->ExpectedKind)
                    {
                        InterlockedIncrement64(&Queue->InvalidCqeDropped);
                        continue;
                    }
                    InterlockedExchange(&Entry->CqeReturnedGen, (LONG)cqeGen);
                    KeMemoryBarrier();
                    if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
                        FspRingReleaseEntryAndSlot(Session, Queue, Entry);
                    continue;
                }

                if (prevSg == canceledWaitSg)
                {
                    if (LocalCqe->Kind != Entry->ExpectedKind)
                    {
                        InterlockedIncrement64(&Queue->InvalidCqeDropped);
                        continue;
                    }
                    if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
                        FspRingReleaseEntryAndSlot(Session, Queue, Entry);
                    continue;
                }

                InterlockedIncrement64(&Queue->StaleCqeDropped);
                continue;
            }

            PIRP Irp = Entry->Irp;
            Entry->Irp = 0;
            InterlockedDecrement(&Queue->ActiveInflight);

            if (0 != Irp)
            {
                IoSetTopLevelIrp(Irp);
                if (LocalCqe->Kind != Entry->ExpectedKind)
                {
                    InterlockedIncrement64(&Queue->InvalidCqeDropped);
                    Irp->IoStatus.Information = 0;
                    FspIopCompleteIrp(Irp, STATUS_INTERNAL_ERROR);
                }
                else if (FspFsctlTransactReadKind == Entry->ExpectedKind)
                {
                    FspRingCompleteReadIrp(Session, Queue, Irp, Entry, LocalCqe);
                    InterlockedIncrement64(&Queue->RingCompletions);
                }
                else if (FspFsctlTransactWriteKind == Entry->ExpectedKind)
                {
                    FspRingCompleteWriteIrp(Queue, Irp, Entry, LocalCqe);
                    InterlockedIncrement64(&Queue->RingCompletions);
                }
                else
                {
                    FspRingCompleteQueryInfoIrp(Queue, Irp, Entry, LocalCqe);
                    InterlockedIncrement64(&Queue->RingCompletions);
                }
                IoSetTopLevelIrp(SavedTopLevelIrp);
            }

            FspRingReleaseEntryAndSlot(Session, Queue, Entry);
        }

        if (!MoreAvailable || 0 != ReadAcquire(&Session->Faulted))
            break;
    }

    if (EnteredFs)
        FsRtlExitFileSystem();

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

static ULONG FspRingPumpBackpressure(FSP_RING_SESSION *Session, FSP_RING_QUEUE *Queue)
{
    ULONG Published = 0;
    PIRP SavedTopLevelIrp = IoGetTopLevelIrp();

    while (FSP_RING_STATE_ACTIVE == ReadAcquire(&Session->State) &&
           0 < ReadAcquire(&Queue->BackpressureCount))
    {
        LONG SeqBefore = ReadAcquire(&Queue->SlotReleaseSeq);
        PIRP Irp = IoCsqRemoveNextIrp(&Queue->BackpressureCsq, 0);
        if (0 == Irp)
            break;

        FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
        NTSTATUS Status = FspRingPublishIrpInternal(Session, Queue, Irp, Request, TRUE);
        if (STATUS_SUCCESS == Status)
        {
            Published++;
            continue;
        }

        if (STATUS_RETRY == Status)
        {
            if (!NT_SUCCESS(IoCsqInsertIrpEx(&Queue->BackpressureCsq, Irp, 0, 0)))
            {
                FspIopCompleteCanceledIrp(Irp);
                continue;
            }
            /* RING2C-05：若在 pop->retry 期间有槽位刚归还，立即复试闭合漏唤醒窗口 */
            KeMemoryBarrier();
            if (ReadAcquire(&Queue->SlotReleaseSeq) != SeqBefore)
                continue;
            break;
        }

        if (STATUS_CANCELLED == Status)
        {
            FspIopCompleteCanceledIrp(Irp);
        }
        else
        {
            FsRtlEnterFileSystem();
            IoSetTopLevelIrp(Irp);
            FspIopCompleteIrp(Irp, Status);
            IoSetTopLevelIrp(SavedTopLevelIrp);
            FsRtlExitFileSystem();
        }
    }

    return Published;
}

/* 取消单队列回压与在途 IRP；ReclaimSlots=FALSE 时保留数据槽不提前归还（用于存活进程 FAULTED 隔离） */
static VOID FspRingCancelQueueIrps(
    FSP_RING_SESSION *Session,
    FSP_RING_QUEUE *Queue,
    BOOLEAN ReclaimSlots)
{
    KIRQL Irql;

    KeAcquireSpinLock(&Queue->SqLock, &Irql);
    KeReleaseSpinLock(&Queue->SqLock, Irql);

    KeAcquireSpinLock(&Queue->BackpressureLock, &Irql);
    Queue->BackpressureStopped = TRUE;
    KeReleaseSpinLock(&Queue->BackpressureLock, Irql);

    PIRP BpIrp;
    while (0 != (BpIrp = IoCsqRemoveNextIrp(&Queue->BackpressureCsq, 0)))
    {
        InterlockedIncrement64(&Queue->RingCancelled);
        FspIopCompleteCanceledIrp(BpIrp);
    }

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

            PIRP Irp = Entry->Irp;
            Entry->Irp = 0;
            InterlockedDecrement(&Queue->ActiveInflight);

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
                LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, gen);
                InterlockedExchange(&Entry->StateAndGen, canceledWaitSg);
            }
        }
        else if (ReclaimSlots &&
                 (FSP_RING_ENTRY_CANCELED_WAIT_CQE == st || FSP_RING_ENTRY_CANCELING == st))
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

    /* 仅对已发布会话执行 CQ 冲刷与 IRP 取消（RING2C-01：绝不对未发布/未映射队列解引用空 Header 或未初始化 CSQ） */
    if (Published && 0 != Session->Queues)
    {
        if (0 == ReadAcquire(&Session->ProcessExited) &&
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

        for (UINT32 q = 0; q < Session->QueueCount; q++)
        {
            if (Session->Queues[q].Initialized)
                FspRingCancelQueueIrps(Session, &Session->Queues[q], TRUE);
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

    if (0 != Session->Queues)
    {
        for (UINT32 q = 0; q < Session->QueueCount; q++)
        {
            if (0 != Session->Queues[q].UserWakeEvent)
            {
                ObDereferenceObject(Session->Queues[q].UserWakeEvent);
                Session->Queues[q].UserWakeEvent = 0;
            }
        }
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
        FSP_RING_CAP_FASTIO_INLINE;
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

    if (!FspRingIsPowerOfTwo(SqDepth) || SqDepth < FSP_RING_MIN_QUEUE_DEPTH || SqDepth > FSP_RING_MAX_QUEUE_DEPTH)
        return STATUS_INVALID_PARAMETER;
    if (!FspRingIsPowerOfTwo(CqDepth) || CqDepth < FSP_RING_MIN_QUEUE_DEPTH || CqDepth > FSP_RING_MAX_QUEUE_DEPTH)
        return STATUS_INVALID_PARAMETER;
    if (SmallSlots < FSP_RING_MIN_SMALL_SLOTS || SmallSlots > FSP_RING_MAX_SMALL_SLOTS)
        return STATUS_INVALID_PARAMETER;
    if (LargeSlots < FSP_RING_MIN_LARGE_SLOTS || LargeSlots > FSP_RING_MAX_LARGE_SLOTS)
        return STATUS_INVALID_PARAMETER;

    for (UINT32 q = 0; q < QueueCount; q++)
    {
        if (0 == In.UserWakeEventHandles[q])
            return STATUS_INVALID_HANDLE;
    }
    for (UINT32 q = QueueCount; q < FSP_RING_MAX_QUEUES; q++)
    {
        if (0 != In.UserWakeEventHandles[q])
            return STATUS_INVALID_PARAMETER;
    }

    SIZE_T SqBytes = 0, CqBytes = 0, SmallBytes = 0, LargeBytes = 0;
    SIZE_T SqOffset = FSP_RING_PAGE_SIZE;
    SIZE_T CqOffset = 0, SmallOffset = 0, LargeOffset = 0, QueueStride = 0, TotalSize = 0;

    if (!NT_SUCCESS(RtlSizeTMult(SqDepth, sizeof(FSP_RING_SQE), &SqBytes)) ||
        !NT_SUCCESS(RtlSizeTMult(CqDepth, sizeof(FSP_RING_CQE), &CqBytes)) ||
        !NT_SUCCESS(RtlSizeTMult(SmallSlots, FSP_RING_SMALL_SLOT_SIZE, &SmallBytes)) ||
        !NT_SUCCESS(RtlSizeTMult(LargeSlots, FSP_RING_LARGE_SLOT_SIZE, &LargeBytes)))
        return STATUS_INTEGER_OVERFLOW;

    SqBytes = FSP_FSCTL_ALIGN_UP(SqBytes, FSP_RING_PAGE_SIZE);
    CqBytes = FSP_FSCTL_ALIGN_UP(CqBytes, FSP_RING_PAGE_SIZE);

    if (!NT_SUCCESS(RtlSizeTAdd(SqOffset, SqBytes, &CqOffset)) ||
        !NT_SUCCESS(RtlSizeTAdd(CqOffset, CqBytes, &SmallOffset)) ||
        !NT_SUCCESS(RtlSizeTAdd(SmallOffset, SmallBytes, &LargeOffset)) ||
        !NT_SUCCESS(RtlSizeTAdd(LargeOffset, LargeBytes, &QueueStride)) ||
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

    KeInitializeEvent(&Session->WatchdogStopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Session->FaultedEvent, NotificationEvent, FALSE);

    /* RING2C-07：显式 64 B 运行时对齐分配每队列结构体数组 */
    Session->QueuesRaw = FspAllocNonPaged(sizeof(FSP_RING_QUEUE) * QueueCount + FSP_RING_CACHELINE_SIZE);
    if (0 == Session->QueuesRaw)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_passive;
    }
    Session->Queues = (FSP_RING_QUEUE *)(((UINT_PTR)Session->QueuesRaw + (FSP_RING_CACHELINE_SIZE - 1U)) &
                                         ~(UINT_PTR)(FSP_RING_CACHELINE_SIZE - 1U));
    RtlZeroMemory(Session->Queues, sizeof(FSP_RING_QUEUE) * QueueCount);

    /* RING2C-01：先无失败地完整初始化全部队列的锁、链表、事件与 CSQ，再执行可能失败的引用与分配 */
    for (UINT32 q = 0; q < QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        Q->QueueId = q;
        KeInitializeSpinLock(&Q->SqLock);
        KeInitializeSpinLock(&Q->CqLock);
        KeInitializeSpinLock(&Q->PoolLock);
        KeInitializeSpinLock(&Q->BackpressureLock);
        InitializeListHead(&Q->BackpressureList);
        KeInitializeEvent(&Q->StopWaitEvent, NotificationEvent, FALSE);
        IoCsqInitializeEx(&Q->BackpressureCsq,
            FspRingBpInsertIrpEx,
            FspRingBpRemoveIrp,
            FspRingBpPeekNextIrp,
            FspRingBpAcquireLock,
            FspRingBpReleaseLock,
            FspRingBpCompleteCanceledIrp);
        Q->Initialized = TRUE;
    }

    for (UINT32 q = 0; q < QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];

        Status = ObReferenceObjectByHandle(
            (HANDLE)(UINT_PTR)In.UserWakeEventHandles[q],
            EVENT_MODIFY_STATE | SYNCHRONIZE,
            *ExEventObjectType,
            UserMode,
            (PVOID *)&Q->UserWakeEvent,
            0);
        if (!NT_SUCCESS(Status))
            goto fail_passive;
        if (SynchronizationEvent != Q->UserWakeEvent->Header.Type)
        {
            Status = STATUS_INVALID_PARAMETER;
            goto fail_passive;
        }
        /* RING2C-08：拒绝多队列绑定同一个底层事件对象，防止跨队列误消费唤醒信号 */
        for (UINT32 prev = 0; prev < q; prev++)
        {
            if (Q->UserWakeEvent == Session->Queues[prev].UserWakeEvent)
            {
                Status = STATUS_INVALID_PARAMETER;
                goto fail_passive;
            }
        }

        Q->Inflight = (FSP_RING_INFLIGHT_ENTRY *)FspAllocNonPaged(
            sizeof(FSP_RING_INFLIGHT_ENTRY) * SqDepth);
        Q->FreeInflightStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * SqDepth);
        Q->FreeSmallStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * SmallSlots);
        Q->FreeLargeStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * LargeSlots);
        if (0 == Q->Inflight || 0 == Q->FreeInflightStack ||
            0 == Q->FreeSmallStack || 0 == Q->FreeLargeStack)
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
    Session->HeaderOffset = FSP_RING_HEADER_OFFSET;
    Session->StatsOffset = FSP_RING_STATS_OFFSET;
    Session->SqOffset = SqOffset;
    Session->CqOffset = CqOffset;
    Session->SmallSlotsOffset = SmallOffset;
    Session->LargeSlotsOffset = LargeOffset;
    Session->SharedStats = (FSP_RING_STATS *)((PUINT8)Session->KernelViewBase + Session->StatsOffset);

    for (UINT32 q = 0; q < QueueCount; q++)
    {
        FSP_RING_QUEUE *Q = &Session->Queues[q];
        UINT64 BaseOff = (UINT64)q * (UINT64)QueueStride;
        PUINT8 BasePtr = (PUINT8)Session->KernelViewBase + BaseOff;

        Q->QueueBaseOffset = BaseOff;
        Q->SmallSlotsBaseOffset = BaseOff + SmallOffset;
        Q->LargeSlotsBaseOffset = BaseOff + LargeOffset;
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
    LocalOut.SqCapacity = SqDepth;
    LocalOut.CqCapacity = CqDepth;
    LocalOut.SmallSlotCount = SmallSlots;
    LocalOut.SmallSlotSize = FSP_RING_SMALL_SLOT_SIZE;
    LocalOut.LargeSlotCount = LargeSlots;
    LocalOut.LargeSlotSize = FSP_RING_LARGE_SLOT_SIZE;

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

    if (AllQueues && 0 != (Flags & FSP_RING_DOORBELL_FLAG_WAIT_SQ))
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
                    if (0 != CancelIrp)
                    {
                        InterlockedIncrement64(&Q->RingCancelled);
                        FspIopCompleteCanceledIrp(CancelIrp);
                    }

                    LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, gen);
                    LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, gen);
                    InterlockedExchange(&Entry->StateAndGen, canceledWaitSg);
                    KeMemoryBarrier();
                    if (InterlockedCompareExchange(&Entry->CqeReturnedGen, 0, (LONG)gen) == (LONG)gen)
                    {
                        if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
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
            {
                FSP_RING_QUEUE *Q = &Session->Queues[q];
                DrainedCount += FspRingDrainCqOnce(Session, Q);
                if (0 == ReadAcquire(&Session->Faulted))
                    (VOID)FspRingPumpBackpressure(Session, Q);
            }
        }
        else
        {
            DrainedCount += FspRingDrainCqOnce(Session, TargetQ);
            if (0 == ReadAcquire(&Session->Faulted))
                (VOID)FspRingPumpBackpressure(Session, TargetQ);
        }

        if (0 != FspIoqRetriedIrpCount(Ext->Ioq))
            (VOID)FspRingDrainRetriedIoq(Session);
    }

    if (0 != (Flags & FSP_RING_DOORBELL_FLAG_WAIT_SQ))
    {
        /* RING2C-08：强制每队列仅允许单 WAIT_SQ 等待者，杜绝多等待者互清 UserNeedsWakeup */
        if (0 != InterlockedCompareExchange(&TargetQ->WaitSqActive, 1, 0))
        {
            FspRingReleaseDoorbellRef(Ext);
            return STATUS_DEVICE_BUSY;
        }

        /* RING2C-12：单独 WAIT_SQ 若发现未消费 CQE 也先内联排空，绝不遗留未处理完成项 */
        if (0 == (Flags & (FSP_RING_DOORBELL_FLAG_DRAIN_CQ | FSP_RING_DOORBELL_FLAG_WAKE)) &&
            TargetQ->LocalCqHead != (UINT32)ReadAcquire(&TargetQ->Header->CqTail))
        {
            DrainedCount += FspRingDrainCqOnce(Session, TargetQ);
            if (0 == ReadAcquire(&Session->Faulted))
                (VOID)FspRingPumpBackpressure(Session, TargetQ);
        }

        UINT32 curSqHead = (UINT32)ReadAcquire(&TargetQ->Header->SqHead);
        BOOLEAN HasNewSq =
            ((UINT32)ReadAcquire(&TargetQ->PublishedSqTail) != curSqHead) ||
            (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State)) ||
            (0 != ReadAcquire(&Session->StopRequested)) ||
            (0 != ReadAcquire(&Session->Faulted));

        /* 仅当本轮刚完成 >= 2 条批量 CQE（高 QD 饱和态）时执行极短跨核传播微复检（32 次 pause ~0.5us）；
         * 轻载 (200 IOPS)、中载 (2000 IOPS) 与 QD1 单条路径严格 0 自旋，杜绝空转。 */
        if (!HasNewSq && DrainedCount >= 2U)
        {
            for (UINT32 sp = 0; sp < 32U; sp++)
            {
                YieldProcessor();
                if ((UINT32)ReadAcquire(&TargetQ->PublishedSqTail) != curSqHead ||
                    FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
                {
                    HasNewSq = TRUE;
                    break;
                }
            }
        }

        if (!HasNewSq)
        {
            InterlockedExchange(&TargetQ->Header->UserNeedsWakeup, 1);
            KeMemoryBarrier();

            if (0 < ReadAcquire(&TargetQ->BackpressureCount))
                (VOID)FspRingPumpBackpressure(Session, TargetQ);

            curSqHead = (UINT32)ReadAcquire(&TargetQ->Header->SqHead);
            HasNewSq =
                ((UINT32)ReadAcquire(&TargetQ->PublishedSqTail) != curSqHead) ||
                (TargetQ->LocalCqHead != (UINT32)ReadAcquire(&TargetQ->Header->CqTail)) ||
                (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State)) ||
                (0 != ReadAcquire(&Session->StopRequested)) ||
                (0 != ReadAcquire(&Session->Faulted));

            if (HasNewSq)
            {
                InterlockedExchange(&TargetQ->Header->UserNeedsWakeup, 0);
            }
            else
            {
                PVOID WaitObjects[2];
                WaitObjects[0] = TargetQ->UserWakeEvent;
                WaitObjects[1] = &TargetQ->StopWaitEvent;

                /* 有界等待（上限 1000 ms，对齐 WinFsp TransactTimeout）并在等待期间退出临界区，
                 * 确保空闲等待绝不阻碍 TerminateProcess 正常内核 APC 与线程终止。 */
                UINT32 EffectiveTimeoutMs =
                    (0 == In->TimeoutMs || In->TimeoutMs > 1000U) ? 1000U : In->TimeoutMs;
                LARGE_INTEGER Timeout;
                Timeout.QuadPart = -(LONGLONG)EffectiveTimeoutMs * 10000LL;
                UINT64 ExpirationTime = KeQueryInterruptTime() + (UINT64)EffectiveTimeoutMs * 10000ULL;

                BOOLEAN LeftFs = KeAreApcsDisabled();
                if (LeftFs)
                    FsRtlExitFileSystem();

                for (;;)
                {
                    NTSTATUS WaitStatus = KeWaitForMultipleObjects(
                        2, WaitObjects, WaitAny, Executive, KernelMode, TRUE, &Timeout, 0);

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
                        if ((UINT32)ReadAcquire(&TargetQ->PublishedSqTail) !=
                            (UINT32)ReadAcquire(&TargetQ->Header->SqHead))
                            break;
                        UINT64 Now = KeQueryInterruptTime();
                        if (ExpirationTime <= Now)
                            break;
                        Timeout.QuadPart = (LONGLONG)Now - (LONGLONG)ExpirationTime;
                        continue;
                    }
                    break;
                }

                if (LeftFs)
                    FsRtlEnterFileSystem();

                InterlockedExchange(&TargetQ->Header->UserNeedsWakeup, 0);
            }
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
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}
