/**
 * @file sys/ring.c
 *
 * [长期有效] FSP-Ring v1.3 内核态混合 Pull 传输实现（批次 2D）：
 *   共享 PendingCsq (Pull SQ) + LIFO 空闲工作线程栈唤醒 + 每工作线程独立 CQ/Slot/Inflight + FastIo 2 跳批量拉取。
 *
 * 硬不变式摘要：
 *   - RING-01: 内核私有 FSP_RING_SESSION / FSP_RING_QUEUE 保存权威元数据与 PublishedSqTail；
 *              CQE 批量单次快照复制到内核栈后逐字段校验（含 Epoch/QueueId/Gen/Slot/保留位），绝不 Double-Fetch。
 *   - RING-02: StateAndGen 单字原子 CAS + CANCELING 独占过渡态 + 代际绑定 CqeReturnedGen 保障 IRP 唯一终结
 *              与 DataSlot 安全归还。
 *   - RING-03: 单一驱动自有 Section + 锁定 MDL (MdlMappingNoExecute, PAGE_READWRITE)；
 *              卷级每核 Cache-Aware Rundown (PublishRundown + DoorbellRundown) 替代热路径全局自旋锁；
 *              轻量 ProcessWatchdog 线程零热路径开销监测 OwnerProcess 终止与 FAULTED，支持重复句柄强杀毫秒级回收。
 *   - RING-04: 共享 PendingCsq + PendingLock 内原子 LIFO IdleStack（零轻载空转、零饱和态客户端唤醒风暴、零丢唤醒），
 *              每工作线程独立 5-CL 环头、Sq/Cq、Small/Large 槽池、SqLock/CqLock/PoolLock、内核私有 WakeEvent 与热路径计数器；
 *              全局零嵌套自旋锁（PendingLock / SqLock / CqLock / PoolLock 均为叶锁）。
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
#define FSP_RING_ENTRY_CANCELING_CQE_SEEN   6U /* RING2D-04：CANCELING 窗口内同代 CQE 已先到达，单字 CAS 消去 ABA */

#define FSP_RING_CQ_DRAIN_BATCH             8U /* 单批在 CqLock 下弹出 8 * 128 B = 1 KiB 至内核栈，锁外 PASSIVE 完成 */

typedef struct _FSP_RING_PEEK_FILTER
{
    BOOLEAN AllowSmall;
    BOOLEAN AllowLarge;
    BOOLEAN SawIneligible;
} FSP_RING_PEEK_FILTER;

typedef struct _FSP_RING_INFLIGHT_ENTRY
{
    volatile LONG StateAndGen;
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

    /* 本工作线程独立 O(1) 资源池（Inflight / SmallSlot / LargeSlot） */
    KSPIN_LOCK PoolLock;
    FSP_RING_INFLIGHT_ENTRY *Inflight;
    UINT32 *FreeInflightStack;
    UINT32 FreeInflightTop;
    UINT32 *FreeSmallStack;
    UINT32 FreeSmallTop;
    UINT32 *FreeLargeStack;
    UINT32 FreeLargeTop;

    /* 本工作线程内核私有自动复位唤醒事件（由 PendingLock 下 LIFO IdleStack 精确唤醒） */
    KEVENT WakeEvent;
    volatile LONG WaitSqActive;
    volatile LONG SlotReturnEpoch;
    BOOLEAN Initialized;

    /* 本工作线程独立热路径可观测计数器（避免跨工作线程 Cache Line False Sharing） */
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
    UINT32 MaxPullBatch;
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

/* ==================== 共享 PendingCsq (Pull SQ) + LIFO 空闲工作线程栈 ==================== */

/* RING2D-01：DISPATCH_LEVEL 零分页访问——仅读取 FspRingTryPostIrp 在 PASSIVE_LEVEL 固化于非分页 IRP 头部的槽类型 */
static inline UINT32 FspRingGetIrpSlotKind(PIRP Irp)
{
    return FspIrpTimestamp(Irp);
}

static NTSTATUS FspRingPendingInsertIrpEx(PIO_CSQ Csq, PIRP Irp, PVOID InsertContext)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, PendingCsq);
    UINT32 *PWakeWorkerId = (UINT32 *)InsertContext;

    if (0 != PWakeWorkerId)
        *PWakeWorkerId = FSP_RING_QUEUE_ALL;

    if (Session->PendingStopped || FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
        return STATUS_CANCELLED;

    InsertTailList(&Session->PendingList, &Irp->Tail.Overlay.ListEntry);
    LONG newPending = InterlockedIncrement(&Session->PendingCount);

    /* 在同一 PendingLock 下按 LIFO 决定是否唤醒 1 名最近刚热过的空闲工作线程：
     * - 轻载/QD1：ActiveWorkers==0 时仅唤醒栈顶 1 核（持续热 Cache，零额外唤醒）；
     * - 饱和态：当全部工作线程已活跃 (IdleTop==0) 时客户端零 KeSetEvent，彻底消除 2C 客户端唤醒风暴；
     * - 并发爬坡/大块：PendingCount > ActiveWorkers 或 >64 KiB 大块立即按需拉起 1 名空闲核并行。 */
    if (0 != PWakeWorkerId && Session->IdleTop > 0)
    {
        BOOLEAN IsLarge = (FSP_RING_SLOT_KIND_LARGE == FspRingGetIrpSlotKind(Irp));
        LONG active = Session->ActiveWorkers;
        if (0 == active || newPending > active || IsLarge)
        {
            LONG idx = InterlockedDecrement(&Session->IdleTop);
            UINT32 w = Session->IdleStack[idx];
            Session->WorkerIsIdle[w] = FALSE;
            InterlockedIncrement(&Session->ActiveWorkers);
            *PWakeWorkerId = w;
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
            (FSP_RING_SLOT_KIND_SMALL == SlotKind && Filter->AllowSmall) ||
            (FSP_RING_SLOT_KIND_LARGE == SlotKind && Filter->AllowLarge))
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

static VOID FspRingPendingCompleteCanceledIrp(PIO_CSQ Csq, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Csq);
    FspIopCompleteCanceledIrp(Irp);
}

/* 必须在持有 Session->PendingLock 时调用：检查队列中是否存在匹配当前槽位过滤器的待处理 IRP */
static BOOLEAN FspRingHasEligiblePendingLocked(
    FSP_RING_SESSION *Session,
    BOOLEAN AllowSmall,
    BOOLEAN AllowLarge)
{
    PLIST_ENTRY Head = &Session->PendingList;
    for (PLIST_ENTRY Entry = Head->Flink; Entry != Head; Entry = Entry->Flink)
    {
        PIRP Cand = CONTAINING_RECORD(Entry, IRP, Tail.Overlay.ListEntry);
        UINT32 SlotKind = FspRingGetIrpSlotKind(Cand);
        if (FSP_RING_SLOT_KIND_NONE == SlotKind ||
            (FSP_RING_SLOT_KIND_SMALL == SlotKind && AllowSmall) ||
            (FSP_RING_SLOT_KIND_LARGE == SlotKind && AllowLarge))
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
        if (0 != Session->Queues && Session->Queues[0].Initialized)
            InterlockedIncrement64(&Session->Queues[0].RingCancelled);
        FspIopCompleteCanceledIrp(Irp);
    }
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

    KeAcquireSpinLock(&Queue->PoolLock, &Irql);

    InterlockedExchange(&Entry->StateAndGen, FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_FREE, Gen));
    if (FSP_RING_SLOT_KIND_SMALL == DataSlotKind && DataSlotId < Session->SmallSlotCount)
        Queue->FreeSmallStack[Queue->FreeSmallTop++] = DataSlotId;
    else if (FSP_RING_SLOT_KIND_LARGE == DataSlotKind && DataSlotId < Session->LargeSlotCount)
        Queue->FreeLargeStack[Queue->FreeLargeTop++] = DataSlotId;

    Queue->FreeInflightStack[Queue->FreeInflightTop++] = SlotIndex;

    KeReleaseSpinLock(&Queue->PoolLock, Irql);

    InterlockedIncrement(&Queue->SlotReturnEpoch);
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
    UINT32 availInflight, availSmall, availLarge, availSq;

    KeAcquireSpinLock(&Queue->PoolLock, &Irql);
    availInflight = Queue->FreeInflightTop;
    availSmall = Queue->FreeSmallTop;
    availLarge = Queue->FreeLargeTop;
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

    /* 4. 在无锁 PASSIVE_LEVEL 逐条预留私有槽、拷贝写载荷并构造栈上 128 B SQE（<= 1 KiB 栈） */
    FSP_RING_SQE LocalSqes[FSP_RING_MAX_PULL_BATCH];
    FSP_RING_INFLIGHT_ENTRY *PreparedEntries[FSP_RING_MAX_PULL_BATCH];
    PIRP PreparedIrps[FSP_RING_MAX_PULL_BATCH];
    UINT32 PreparedCount = 0;
    ULONG ReadCnt = 0, WriteCnt = 0, QInfoCnt = 0;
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

        if (0 == Request || Irp->Cancel ||
            FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) ||
            0 != ReadAcquire(&Session->Faulted))
        {
            InterlockedIncrement64(&Queue->RingCancelled);
            FspIopCompleteCanceledIrp(Irp);
            continue;
        }

        FSP_RING_INFLIGHT_ENTRY *Entry = 0;
        if (!FspRingReserveEntryAndSlot(Session, Queue, Kind, Length, &Entry))
        {
            /* 槽位意外不足（如极端并发竞争）：安全重插回 PendingCsq，失败则取消终结 */
            InterlockedIncrement64(&Queue->SlotExhausted);
            UINT32 WakeId = FSP_RING_QUEUE_ALL;
            if (!NT_SUCCESS(IoCsqInsertIrpEx(&Session->PendingCsq, Irp, 0, &WakeId)))
            {
                InterlockedIncrement64(&Queue->RingCancelled);
                FspIopCompleteCanceledIrp(Irp);
            }
            else if (FSP_RING_QUEUE_ALL != WakeId)
            {
                InterlockedIncrement64(&Session->Queues[WakeId].UserWakeupsSignaled);
                KeSetEvent(&Session->Queues[WakeId].WakeEvent, IO_NO_INCREMENT, FALSE);
            }
            continue;
        }

        if (FspFsctlTransactWriteKind == Kind && 0 < Length)
        {
            if (Irp->Cancel)
            {
                FspRingReleaseEntryAndSlot(Session, Queue, Entry);
                InterlockedIncrement64(&Queue->RingCancelled);
                FspIopCompleteCanceledIrp(Irp);
                continue;
            }
            PVOID SystemAddress = MmGetSystemAddressForMdlSafe(
                Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
            if (0 == SystemAddress)
            {
                FspRingReleaseEntryAndSlot(Session, Queue, Entry);
                FsRtlEnterFileSystem();
                IoSetTopLevelIrp(Irp);
                FspIopCompleteIrp(Irp, STATUS_INSUFFICIENT_RESOURCES);
                IoSetTopLevelIrp(SavedTopLevelIrp);
                FsRtlExitFileSystem();
                continue;
            }
            RtlCopyMemory((PUINT8)Session->KernelViewBase + Entry->DataOffset, SystemAddress, Length);
        }

        FSP_RING_SQE *LocalSqe = &LocalSqes[PreparedCount];
        RtlZeroMemory(LocalSqe, sizeof(*LocalSqe));
        LocalSqe->RequestId = Entry->RequestId;
        LocalSqe->Kind = Kind;
        if (BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
            LocalSqe->Flags |= FSP_RING_SQE_FLAG_PAGING_IO;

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
            ReadCnt++;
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
            WriteCnt++;
        }
        else
        {
            LocalSqe->UserContext = Request->Req.QueryInformation.UserContext;
            LocalSqe->UserContext2 = Request->Req.QueryInformation.UserContext2;
            QInfoCnt++;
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
        KeReleaseSpinLock(&Queue->SqLock, Irql);
        for (UINT32 k = 0; k < PreparedCount; k++)
        {
            FspRingReleaseEntryAndSlot(Session, Queue, PreparedEntries[k]);
            InterlockedIncrement64(&Queue->RingCancelled);
            FspIopCompleteCanceledIrp(PreparedIrps[k]);
        }
        return 0;
    }

    /* RING2D-03：提交前在 SqLock 下逐条复检 Irp->Cancel，已取消条目绝不发布到共享 SQ，锁外统一回滚终结 */
    UINT32 CommittedCount = 0;
    UINT32 CanceledCount = 0;
    FSP_RING_INFLIGHT_ENTRY *CanceledEntries[FSP_RING_MAX_PULL_BATCH];
    PIRP CanceledIrps[FSP_RING_MAX_PULL_BATCH];
    ULONG CommittedRead = 0, CommittedWrite = 0, CommittedQInfo = 0;

    for (UINT32 k = 0; k < PreparedCount; k++)
    {
        FSP_RING_INFLIGHT_ENTRY *Entry = PreparedEntries[k];
        PIRP Irp = PreparedIrps[k];
        if (Irp->Cancel)
        {
            CanceledEntries[CanceledCount] = Entry;
            CanceledIrps[CanceledCount] = Irp;
            CanceledCount++;
            continue;
        }
        UINT32 sqIdx = (Queue->LocalSqTail + CommittedCount) & Session->SqMask;

        Entry->Irp = Irp;
        InterlockedIncrement(&Queue->ActiveInflight);
        InterlockedExchange(&Entry->StateAndGen,
            FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_INFLIGHT, Entry->Generation));
        RtlCopyMemory(&Queue->SqEntries[sqIdx], &LocalSqes[k], sizeof(FSP_RING_SQE));
        CommittedCount++;
        if (FspFsctlTransactReadKind == LocalSqes[k].Kind)
            CommittedRead++;
        else if (FspFsctlTransactWriteKind == LocalSqes[k].Kind)
            CommittedWrite++;
        else
            CommittedQInfo++;
    }

    if (0 < CommittedCount)
    {
        Queue->LocalSqTail += CommittedCount;
        WriteRelease(&Queue->PublishedSqTail, (LONG)Queue->LocalSqTail);
        WriteRelease(&Queue->Header->SqTail, (LONG)Queue->LocalSqTail);
    }

    KeReleaseSpinLock(&Queue->SqLock, Irql);

    for (UINT32 c = 0; c < CanceledCount; c++)
    {
        FspRingReleaseEntryAndSlot(Session, Queue, CanceledEntries[c]);
        InterlockedIncrement64(&Queue->RingCancelled);
        FspIopCompleteCanceledIrp(CanceledIrps[c]);
    }

    if (0 < CommittedCount)
    {
        InterlockedAdd64(&Queue->RingRequestsRouted, (LONG64)CommittedCount);
        if (0 < CommittedRead)
            InterlockedAdd64(&Queue->ReadRequestsRouted, (LONG64)CommittedRead);
        if (0 < CommittedWrite)
            InterlockedAdd64(&Queue->WriteRequestsRouted, (LONG64)CommittedWrite);
        if (0 < CommittedQInfo)
            InterlockedAdd64(&Queue->QueryInfoRequestsRouted, (LONG64)CommittedQInfo);
    }

    UNREFERENCED_PARAMETER(ReadCnt);
    UNREFERENCED_PARAMETER(WriteCnt);
    UNREFERENCED_PARAMETER(QInfoCnt);
    return CommittedCount;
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
            Eligible = TRUE;
            SlotKind = FSP_RING_SLOT_KIND_NONE;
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

    /* RING2D-01：在 PASSIVE_LEVEL 将槽位类别写入非分页 IRP::DriverContext[0]，杜绝 DISPATCH_LEVEL 访问分页 Request */
    FspIrpTimestamp(Irp) = SlotKind;

    /* v1.3 极薄发布路径：仅入共享 PendingCsq，锁内按 LIFO 决定是否唤醒 1 名空闲工作线程；
     * 饱和态当所有工作线程均已活跃 (IdleTop==0) 时，客户端零 KeSetEvent、零槽位预留、零跨核猜测。 */
    UINT32 WakeWorkerId = FSP_RING_QUEUE_ALL;
    NTSTATUS Status = IoCsqInsertIrpEx(&Session->PendingCsq, Irp, 0, &WakeWorkerId);
    if (NT_SUCCESS(Status))
    {
        if (FSP_RING_QUEUE_ALL != WakeWorkerId)
        {
            InterlockedIncrement64(&Session->Queues[WakeWorkerId].UserWakeupsSignaled);
            KeSetEvent(&Session->Queues[WakeWorkerId].WakeEvent, IO_NO_INCREMENT, FALSE);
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
                LONG cancelingCqeSeenSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING_CQE_SEEN, cqeGen);
                LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, cqeGen);

                if (prevSg == cancelingSg || prevSg == canceledWaitSg)
                {
                    /* RING2D-11：取消后归槽路径同样拒绝错 Kind 或 STATUS_PENDING 违规 CQE */
                    if (LocalCqe->Kind != Entry->ExpectedKind ||
                        STATUS_PENDING == (NTSTATUS)LocalCqe->IoStatus.Status)
                    {
                        InterlockedIncrement64(&Queue->InvalidCqeDropped);
                        continue;
                    }
                    if (prevSg == cancelingSg)
                    {
                        /* RING2D-04：单字带代际 CAS 推进至 CANCELING_CQE_SEEN，彻底消除 CqeReturnedGen ABA */
                        if (InterlockedCompareExchange(&Entry->StateAndGen, cancelingCqeSeenSg, cancelingSg) == cancelingSg)
                            continue;
                    }
                    if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
                    {
                        FspRingReleaseEntryAndSlot(Session, Queue, Entry);
                        TotalProcessed++;
                    }
                    continue;
                }

                InterlockedIncrement64(&Queue->StaleCqeDropped);
                continue;
            }

            TotalProcessed++;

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

    /* RING2D-09：若刚归还槽位且共享待办非空同时有空闲同伴，唤醒 1 名同伴消除归槽漏唤醒窗口 */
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
            LONG idx = InterlockedDecrement(&Session->IdleTop);
            WakePeer = Session->IdleStack[idx];
            Session->WorkerIsIdle[WakePeer] = FALSE;
            InterlockedIncrement(&Session->ActiveWorkers);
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
        FSP_RING_CAP_CONCURRENT_NONCACHED_WRITE;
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
    if (0 != In.Flags)
        return STATUS_INVALID_PARAMETER;

    UINT32 QueueCount = (0 == In.QueueCount) ? FSP_RING_DEFAULT_QUEUES : In.QueueCount;
    if (QueueCount < FSP_RING_MIN_QUEUES || QueueCount > FSP_RING_MAX_QUEUES)
        return STATUS_INVALID_PARAMETER;

    UINT32 SqDepth = (0 == In.SqDepth) ? FSP_RING_DEFAULT_QUEUE_DEPTH : In.SqDepth;
    UINT32 CqDepth = (0 == In.CqDepth) ? FSP_RING_DEFAULT_QUEUE_DEPTH : In.CqDepth;
    UINT32 SmallSlots = (0 == In.SmallSlotCount) ? FSP_RING_DEFAULT_SMALL_SLOTS : In.SmallSlotCount;
    UINT32 LargeSlots = (0 == In.LargeSlotCount) ? FSP_RING_DEFAULT_LARGE_SLOTS : In.LargeSlotCount;
    UINT32 MaxPullBatch = (0 == In.MaxPullBatch) ? FSP_RING_DEFAULT_PULL_BATCH : In.MaxPullBatch;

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
            BOOLEAN HasCap, AllowSmall, AllowLarge;
            LONG SlotEpochSnap = ReadAcquire(&TargetQ->SlotReturnEpoch);
            KeAcquireSpinLock(&TargetQ->PoolLock, &Irql);
            HasCap = (TargetQ->FreeInflightTop > 0);
            AllowSmall = (TargetQ->FreeSmallTop > 0);
            AllowLarge = (TargetQ->FreeLargeTop > 0);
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
                      (HasCap && FspRingHasEligiblePendingLocked(Session, AllowSmall, AllowLarge))))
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
