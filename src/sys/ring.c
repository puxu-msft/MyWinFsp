/**
 * @file sys/ring.c
 *
 * [长期有效] FSP-Ring v1 内核态共享内存 SPSC 传输实现（2B 最小 PoC 切片）。
 *
 * 硬不变式摘要：
 *   - RING-01: 内核私有 FSP_RING_SESSION 保存权威元数据；CQE 整条单次拷贝到栈后验证，绝不 Double-Fetch。
 *   - RING-02: StateAndGen 单字原子 CAS 保障 IRP 唯一终结；DataSlot 仅在最终完成/取消后归还。
 *   - RING-03: 单一驱动自有 Section + 锁定 MDL (MdlMappingNoExecute, PAGE_READWRITE)；
 *              OwnerProcess 纳入泵线程等待列表，支持带重复句柄场景下强杀进程毫秒级自动回收。
 *   - RING-04: 严格 SPSC + 双边屏障睡眠协议（NeedsWakeup -> KeMemoryBarrier -> 复查谓词 -> Wait）。
 *   - RING-08: 仅路由 Read / Write (<= 1 MiB) / QueryInformation；其余与未附着时零开销走既有 IOQ。
 *   - RING-12: 全部内核分配使用 FspAllocNonPaged (POOL_NX_OPTIN / DrvRtPoolNxOptIn)，全版本兼容 HVCI。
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

#define FSP_RING_SHORT_SPIN_ITERS           48U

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

typedef struct _FSP_RING_SESSION
{
    PDEVICE_OBJECT FsvolDeviceObject;
    PEPROCESS OwnerProcess;
    HANDLE OwnerProcessId;

    /* 显式会话对象引用计数（初值 1 归属卷绑定；异步工作项额外持有 1；归零才 FspFree） */
    volatile LONG SessionRefCount;

    /* 会话状态与发布者排空保护 */
    volatile LONG State;
    volatile LONG Faulted;
    volatile LONG StopRequested;
    volatile LONG ProcessExited;
    volatile LONG RundownOnce;
    volatile LONG AsyncCleanupQueued;
    KEVENT RundownDoneEvent;
    EX_RUNDOWN_REF PublishRundown;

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
    UINT32 SqCapacity;
    UINT32 SqMask;
    UINT32 CqCapacity;
    UINT32 CqMask;
    UINT32 SmallSlotCount;
    UINT32 LargeSlotCount;
    UINT32 MaxInflight;
    UINT64 HeaderOffset;
    UINT64 StatsOffset;
    UINT64 SqOffset;
    UINT64 CqOffset;
    UINT64 SmallSlotsOffset;
    UINT64 LargeSlotsOffset;

    /* 共享区内核指针（指向锁定非分页系统映射） */
    FSP_RING_QUEUE_HEADER *Header;
    FSP_RING_STATS *SharedStats;
    FSP_RING_SQE *SqEntries;
    FSP_RING_CQE *CqEntries;

    /* SPSC 内核私有权威尾/头索引与单调防倒退游标（统一无符号 UINT32 模运算，RINGPOC-05） */
    FAST_MUTEX SqLock;
    UINT32 LocalSqTail;
    UINT32 LastSeenSqHead;
    UINT32 LocalCqHead;
    UINT32 LastSeenCqTail;

    /* 资源池锁与 O(1) 空闲栈（Inflight / SmallSlot / LargeSlot） */
    KSPIN_LOCK PoolLock;
    FSP_RING_INFLIGHT_ENTRY *Inflight;
    UINT32 *FreeInflightStack;
    UINT32 FreeInflightTop;
    UINT32 *FreeSmallStack;
    UINT32 FreeSmallTop;
    UINT32 *FreeLargeStack;
    UINT32 FreeLargeTop;

    /* 回压队列（IoCsq：支持发布前标准取消 + 环满/槽满零死锁） */
    KSPIN_LOCK BackpressureLock;
    LIST_ENTRY BackpressureList;
    IO_CSQ BackpressureCsq;
    volatile LONG BackpressureCount;
    BOOLEAN BackpressureStopped;

    /* 事件对象与内核泵线程 */
    PKEVENT UserWakeEvent;
    PKEVENT KernelDoorbellEvent;
    KEVENT KernelInternalEvent;
    PETHREAD PumpThreadObject;

    /* 内核私有权威可观测计数器（定期镜像到 SharedStats） */
    volatile LONG64 RingRequestsRouted;
    volatile LONG64 ReadRequestsRouted;
    volatile LONG64 WriteRequestsRouted;
    volatile LONG64 QueryInfoRequestsRouted;
    volatile LONG64 RingCompletions;
    volatile LONG64 RingCancelled;
    volatile LONG64 FallbackCount;
    volatile LONG64 DoorbellCalls;
    volatile LONG64 SlotExhausted;
    volatile LONG64 StaleCqeDropped;
    volatile LONG64 InvalidCqeDropped;
    volatile LONG64 UserWakeupsSignaled;
    volatile LONG64 KernelWakeupsSignaled;
    volatile LONG ActiveInflight;
} FSP_RING_SESSION;

static VOID FspRingVolumeDetachInternal(
    PDEVICE_OBJECT FsvolDeviceObject,
    PVOID TargetSession,
    BOOLEAN CancelIrps,
    FSP_RING_STATS *OutFinalStats);

static VOID FspRingAsyncCleanupWork(PVOID Context);

/* 卷级自旋锁原子完成“取 RingSession 指针 + 取 PublishRundown 引用”（RINGPOC-01） */
static FSP_RING_SESSION *FspRingAcquireSessionRef(FSP_FSVOL_DEVICE_EXTENSION *Ext)
{
    /* 未附着 Ring 时单次无锁检查直接返回，零开销 */
    if (0 == ReadPointerAcquire((PVOID volatile *)&Ext->RingSession))
        return 0;

    KIRQL Irql;
    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    FSP_RING_SESSION *Session = Ext->RingSession;
    if (0 != Session && !ExAcquireRundownProtection(&Session->PublishRundown))
        Session = 0;
    KeReleaseSpinLock(&Ext->RingLock, Irql);
    return Session;
}

static VOID FspRingSessionAddRef(FSP_RING_SESSION *Session)
{
    InterlockedIncrement(&Session->SessionRefCount);
}

static VOID FspRingSessionRelease(FSP_RING_SESSION *Session)
{
    if (0 != InterlockedDecrement(&Session->SessionRefCount))
        return;

    if (0 != Session->Inflight)
        FspFree(Session->Inflight);
    if (0 != Session->FreeInflightStack)
        FspFree(Session->FreeInflightStack);
    if (0 != Session->FreeSmallStack)
        FspFree(Session->FreeSmallStack);
    if (0 != Session->FreeLargeStack)
        FspFree(Session->FreeLargeStack);

    PDEVICE_OBJECT FsvolDeviceObject = Session->FsvolDeviceObject;
    FspFree(Session);

    if (0 != FsvolDeviceObject)
        FspDeviceDereference(FsvolDeviceObject);
}

/* 零动态分配排队嵌入式异步清理工作项，并持有独立的 SessionRefCount 防并发 DETACH UAF */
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

/* 将会话置入有界故障态并唤醒内核泵退出（RINGPOC-05） */
static VOID FspRingEnterFaulted(FSP_RING_SESSION *Session)
{
    InterlockedExchange(&Session->Faulted, 1);
    InterlockedExchange(&Session->State, FSP_RING_STATE_FAULTED);
    if (0 != Session->Header)
        InterlockedExchange(&Session->Header->KernelState, FSP_RING_STATE_FAULTED);
    KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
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
    KIRQL Irql;
    UINT32 SmallInUse;
    UINT32 LargeInUse;

    KeAcquireSpinLock(&Session->PoolLock, &Irql);
    SmallInUse = Session->SmallSlotCount - Session->FreeSmallTop;
    LargeInUse = Session->LargeSlotCount - Session->FreeLargeTop;
    KeReleaseSpinLock(&Session->PoolLock, Irql);

    OutStats->RingRequestsRouted = (UINT64)InterlockedCompareExchange64(&Session->RingRequestsRouted, 0, 0);
    OutStats->ReadRequestsRouted = (UINT64)InterlockedCompareExchange64(&Session->ReadRequestsRouted, 0, 0);
    OutStats->WriteRequestsRouted = (UINT64)InterlockedCompareExchange64(&Session->WriteRequestsRouted, 0, 0);
    OutStats->QueryInfoRequestsRouted = (UINT64)InterlockedCompareExchange64(&Session->QueryInfoRequestsRouted, 0, 0);
    OutStats->RingCompletions = (UINT64)InterlockedCompareExchange64(&Session->RingCompletions, 0, 0);
    OutStats->RingCancelled = (UINT64)InterlockedCompareExchange64(&Session->RingCancelled, 0, 0);
    OutStats->FallbackCount = (UINT64)InterlockedCompareExchange64(&Session->FallbackCount, 0, 0);
    OutStats->DoorbellCalls = (UINT64)InterlockedCompareExchange64(&Session->DoorbellCalls, 0, 0);
    OutStats->SlotExhausted = (UINT64)InterlockedCompareExchange64(&Session->SlotExhausted, 0, 0);
    OutStats->StaleCqeDropped = (UINT64)InterlockedCompareExchange64(&Session->StaleCqeDropped, 0, 0);
    OutStats->InvalidCqeDropped = (UINT64)InterlockedCompareExchange64(&Session->InvalidCqeDropped, 0, 0);
    OutStats->UserWakeupsSignaled = (UINT64)InterlockedCompareExchange64(&Session->UserWakeupsSignaled, 0, 0);
    OutStats->KernelWakeupsSignaled = (UINT64)InterlockedCompareExchange64(&Session->KernelWakeupsSignaled, 0, 0);
    OutStats->ActiveInflight = (UINT32)InterlockedCompareExchange(&Session->ActiveInflight, 0, 0);
    OutStats->SmallSlotsInUse = SmallInUse;
    OutStats->LargeSlotsInUse = LargeInUse;
    OutStats->Reserved0 = 0;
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

static VOID FspRingWakeUserIfNeeded(FSP_RING_SESSION *Session, BOOLEAN Force)
{
    if (0 == Session->Header || 0 == Session->UserWakeEvent)
        return;

    KeMemoryBarrier();
    if (Force || 0 != ReadAcquire(&Session->Header->UserNeedsWakeup))
    {
        if (Force || 0 != InterlockedExchange(&Session->Header->UserNeedsWakeup, 0))
        {
            InterlockedIncrement64(&Session->UserWakeupsSignaled);
            KeSetEvent(Session->UserWakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }
}

/* ==================== Backpressure IoCsq 回调 ==================== */

static NTSTATUS FspRingBpInsertIrpEx(PIO_CSQ Csq, PIRP Irp, PVOID InsertContext)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, BackpressureCsq);
    UNREFERENCED_PARAMETER(InsertContext);

    if (Session->BackpressureStopped)
        return STATUS_CANCELLED;

    InsertTailList(&Session->BackpressureList, &Irp->Tail.Overlay.ListEntry);
    InterlockedIncrement(&Session->BackpressureCount);
    return STATUS_SUCCESS;
}

static VOID FspRingBpRemoveIrp(PIO_CSQ Csq, PIRP Irp)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, BackpressureCsq);
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
    InterlockedDecrement(&Session->BackpressureCount);
}

static PIRP FspRingBpPeekNextIrp(PIO_CSQ Csq, PIRP Irp, PVOID PeekContext)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, BackpressureCsq);
    PLIST_ENTRY Head = &Session->BackpressureList;
    PLIST_ENTRY Entry = (0 == Irp) ? Head->Flink : Irp->Tail.Overlay.ListEntry.Flink;
    UNREFERENCED_PARAMETER(PeekContext);

    if (Entry == Head)
        return 0;
    return CONTAINING_RECORD(Entry, IRP, Tail.Overlay.ListEntry);
}

_IRQL_raises_(DISPATCH_LEVEL)
static VOID FspRingBpAcquireLock(PIO_CSQ Csq, _At_(*PIrql, _IRQL_saves_) PKIRQL PIrql)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, BackpressureCsq);
    KeAcquireSpinLock(&Session->BackpressureLock, PIrql);
}

_IRQL_requires_(DISPATCH_LEVEL)
static VOID FspRingBpReleaseLock(PIO_CSQ Csq, _IRQL_restores_ KIRQL Irql)
{
    FSP_RING_SESSION *Session = CONTAINING_RECORD(Csq, FSP_RING_SESSION, BackpressureCsq);
    KeReleaseSpinLock(&Session->BackpressureLock, Irql);
}

static VOID FspRingBpCompleteCanceledIrp(PIO_CSQ Csq, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Csq);
    FspIopCompleteCanceledIrp(Irp);
}

/* ==================== 资源池：一次性预留与释放 (RING-02) ==================== */

static BOOLEAN FspRingReserveEntryAndSlot(
    FSP_RING_SESSION *Session,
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

    KeAcquireSpinLock(&Session->PoolLock, &Irql);

    if (0 == Session->FreeInflightTop)
    {
        KeReleaseSpinLock(&Session->PoolLock, Irql);
        return FALSE;
    }

    if (FSP_RING_SLOT_KIND_SMALL == SlotKind)
    {
        if (0 == Session->FreeSmallTop)
        {
            KeReleaseSpinLock(&Session->PoolLock, Irql);
            return FALSE;
        }
        DataSlotId = Session->FreeSmallStack[--Session->FreeSmallTop];
        DataOffset = Session->SmallSlotsOffset + (UINT64)DataSlotId * FSP_RING_SMALL_SLOT_SIZE;
    }
    else if (FSP_RING_SLOT_KIND_LARGE == SlotKind)
    {
        if (0 == Session->FreeLargeTop)
        {
            KeReleaseSpinLock(&Session->PoolLock, Irql);
            return FALSE;
        }
        DataSlotId = Session->FreeLargeStack[--Session->FreeLargeTop];
        DataOffset = Session->LargeSlotsOffset + (UINT64)DataSlotId * FSP_RING_LARGE_SLOT_SIZE;
    }

    EntryIdx = Session->FreeInflightStack[--Session->FreeInflightTop];
    Entry = &Session->Inflight[EntryIdx];
    Entry->Generation = (Entry->Generation + 1U) & 0xFFFFFFU;
    if (0 == Entry->Generation)
        Entry->Generation = 1U;
    Entry->ExpectedKind = Kind;
    Entry->ExpectedLength = Length;
    Entry->DataSlotId = DataSlotId;
    Entry->DataSlotKind = SlotKind;
    Entry->DataOffset = DataOffset;
    Entry->RequestId = FspRingMakeRequestId(Session->Epoch, Entry->Generation, EntryIdx);
    Entry->Irp = 0;
    InterlockedExchange(&Entry->CqeReturnedGen, 0);
    InterlockedExchange(&Entry->StateAndGen,
        FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_PREPARING, Entry->Generation));

    KeReleaseSpinLock(&Session->PoolLock, Irql);

    *PEntry = Entry;
    return TRUE;
}

static VOID FspRingReleaseEntryAndSlot(
    FSP_RING_SESSION *Session,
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

    KeAcquireSpinLock(&Session->PoolLock, &Irql);

    InterlockedExchange(&Entry->StateAndGen, FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_FREE, Gen));
    if (FSP_RING_SLOT_KIND_SMALL == DataSlotKind && DataSlotId < Session->SmallSlotCount)
        Session->FreeSmallStack[Session->FreeSmallTop++] = DataSlotId;
    else if (FSP_RING_SLOT_KIND_LARGE == DataSlotKind && DataSlotId < Session->LargeSlotCount)
        Session->FreeLargeStack[Session->FreeLargeTop++] = DataSlotId;

    Session->FreeInflightStack[Session->FreeInflightTop++] = SlotIndex;

    KeReleaseSpinLock(&Session->PoolLock, Irql);
}

/* ==================== SQ 发布核心 (RING-02 / RING-04) ==================== */

/* 返回值：
 *   STATUS_SUCCESS              -> 已成功发布到 SQ，且 IRP 已标 pending
 *   STATUS_RETRY                -> 环满或槽满，未标 pending，调用方可入 BackpressureCsq
 *   STATUS_CANCELLED            -> 会话非 Active（已进入 Draining）
 *   其他失败 NTSTATUS           -> 数据不可访问等严重错误
 */
static NTSTATUS FspRingPublishIrpInternal(
    FSP_RING_SESSION *Session,
    PIRP Irp,
    FSP_FSCTL_TRANSACT_REQ *Request,
    BOOLEAN AlreadyPending)
{
    UINT32 Kind = Request->Kind;
    UINT32 Length = 0;
    FSP_RING_INFLIGHT_ENTRY *Entry = 0;
    FSP_RING_SQE LocalSqe;

    if (FspFsctlTransactReadKind == Kind)
        Length = Request->Req.Read.Length;
    else if (FspFsctlTransactWriteKind == Kind)
        Length = Request->Req.Write.Length;

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
        return STATUS_CANCELLED;

    /* 发布前取消检查：直接由准备线程自行回滚预留槽并退出 */
    if (Irp->Cancel)
        return STATUS_CANCELLED;

    /* 一次性预留 InflightEntry + DataSlot（不足即立即返回 STATUS_RETRY，绝不持槽死等） */
    if (!FspRingReserveEntryAndSlot(Session, Kind, Length, &Entry))
        return STATUS_RETRY;

    /* 写请求：在无锁 PASSIVE/APC 级别把客户 MDL 数据拷入内核锁定共享数据槽 */
    if (FspFsctlTransactWriteKind == Kind && 0 < Length)
    {
        if (Irp->Cancel)
        {
            FspRingReleaseEntryAndSlot(Session, Entry);
            return STATUS_CANCELLED;
        }
        PVOID SystemAddress = MmGetSystemAddressForMdlSafe(
            Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
        if (0 == SystemAddress)
        {
            FspRingReleaseEntryAndSlot(Session, Entry);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory((PUINT8)Session->KernelViewBase + Entry->DataOffset, SystemAddress, Length);
    }

    /* 构造栈上 128 B SQE */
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

    /* 串行化 SQ 写入（保证严格单写入者 SPSC 内存序 + SqHead 单调防倒退校验） */
    ExAcquireFastMutex(&Session->SqLock);

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State) || Irp->Cancel)
    {
        ExReleaseFastMutex(&Session->SqLock);
        FspRingReleaseEntryAndSlot(Session, Entry);
        return STATUS_CANCELLED;
    }

    UINT32 rawSqHead = (UINT32)ReadAcquire(&Session->Header->SqHead);
    UINT32 sqHeadDelta = rawSqHead - Session->LastSeenSqHead;
    UINT32 maxSqHeadDelta = Session->LocalSqTail - Session->LastSeenSqHead;
    if (sqHeadDelta <= maxSqHeadDelta)
    {
        Session->LastSeenSqHead = rawSqHead;
    }
    else
    {
        /* 检测到非法/倒退 SqHead，标记有界故障态并退出发布（RINGPOC-05） */
        InterlockedIncrement64(&Session->InvalidCqeDropped);
        FspRingEnterFaulted(Session);
        ExReleaseFastMutex(&Session->SqLock);
        FspRingReleaseEntryAndSlot(Session, Entry);
        return STATUS_CANCELLED;
    }

    UINT32 sqUsed = Session->LocalSqTail - Session->LastSeenSqHead;
    if (sqUsed >= Session->SqCapacity)
    {
        ExReleaseFastMutex(&Session->SqLock);
        FspRingReleaseEntryAndSlot(Session, Entry);
        return STATUS_RETRY;
    }

    /* 在 SQE 对用户态可见前标定 IRP Pending 并迁移 Entry 至 INFLIGHT */
    if (!AlreadyPending)
        IoMarkIrpPending(Irp);

    Entry->Irp = Irp;
    InterlockedIncrement(&Session->ActiveInflight);
    InterlockedExchange(&Entry->StateAndGen,
        FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_INFLIGHT, Entry->Generation));

    UINT32 sqIdx = Session->LocalSqTail & Session->SqMask;
    RtlCopyMemory(&Session->SqEntries[sqIdx], &LocalSqe, sizeof(LocalSqe));

    Session->LocalSqTail++;
    WriteRelease(&Session->Header->SqTail, (LONG)Session->LocalSqTail);

    ExReleaseFastMutex(&Session->SqLock);

    InterlockedIncrement64(&Session->RingRequestsRouted);
    if (FspFsctlTransactReadKind == Kind)
        InterlockedIncrement64(&Session->ReadRequestsRouted);
    else if (FspFsctlTransactWriteKind == Kind)
        InterlockedIncrement64(&Session->WriteRequestsRouted);
    else
        InterlockedIncrement64(&Session->QueryInfoRequestsRouted);

    FspRingWakeUserIfNeeded(Session, FALSE);
    return STATUS_SUCCESS;
}

/* ==================== 热路径切入点（由 driver.h & wq.c 调用） ==================== */

BOOLEAN FspRingTryPostIrp(
    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension,
    PIRP Irp,
    BOOLEAN BestEffort,
    NTSTATUS *PResult)
{
    UNREFERENCED_PARAMETER(BestEffort);

    /* 卷级自旋锁原子化完成“读取 RingSession + 获取 PublishRundown 引用”（RINGPOC-01） */
    FSP_RING_SESSION *Session = FspRingAcquireSessionRef(FsvolDeviceExtension);
    if (0 == Session)
        return FALSE;

    if (FSP_RING_STATE_ACTIVE != ReadAcquire(&Session->State))
    {
        ExReleaseRundownProtection(&Session->PublishRundown);
        return FALSE;
    }

    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
    BOOLEAN Eligible = FALSE;
    if (0 != Request)
    {
        switch (Request->Kind)
        {
        case FspFsctlTransactReadKind:
            if (Request->Req.Read.Length <= FSP_RING_MAX_PAYLOAD_SIZE &&
                (0 == Request->Req.Read.Length || 0 != Irp->MdlAddress))
                Eligible = TRUE;
            break;
        case FspFsctlTransactWriteKind:
            if (Request->Req.Write.Length <= FSP_RING_MAX_PAYLOAD_SIZE &&
                (0 == Request->Req.Write.Length || 0 != Irp->MdlAddress))
                Eligible = TRUE;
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
        ExReleaseRundownProtection(&Session->PublishRundown);
        return FALSE;
    }

    NTSTATUS Status = STATUS_RETRY;

    /* 若当前无积压回压队列，直接快速发布到 SQ（零线程切换） */
    if (0 == InterlockedCompareExchange(&Session->BackpressureCount, 0, 0))
        Status = FspRingPublishIrpInternal(Session, Irp, Request, FALSE);

    if (STATUS_SUCCESS == Status)
    {
        if (0 != PResult)
            *PResult = STATUS_PENDING;
        ExReleaseRundownProtection(&Session->PublishRundown);
        return TRUE;
    }

    if (STATUS_RETRY == Status)
    {
        InterlockedIncrement64(&Session->SlotExhausted);
        /* 插入可取消回压队列，由内核泵线程在槽位/环空出时立即发布 */
        NTSTATUS BpStatus = IoCsqInsertIrpEx(&Session->BackpressureCsq, Irp, 0, 0);
        if (NT_SUCCESS(BpStatus))
        {
            KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
            if (0 != PResult)
                *PResult = STATUS_PENDING;
            ExReleaseRundownProtection(&Session->PublishRundown);
            return TRUE;
        }
        /* 回压队列已停止 -> 退回传统 IOQ 走统一取消 */
        ExReleaseRundownProtection(&Session->PublishRundown);
        return FALSE;
    }

    if (STATUS_CANCELLED == Status)
    {
        ExReleaseRundownProtection(&Session->PublishRundown);
        return FALSE;
    }

    /* 严重错误（如 MDL 系统映射失败），由 FSP_LEAVE_MJ 按错误完成 */
    ExReleaseRundownProtection(&Session->PublishRundown);
    if (0 != PResult)
        *PResult = Status;
    FspIopCompleteIrp(Irp, Status);
    return TRUE;
}

/* ==================== CQ 完成分发 (RING-01 / RING-02) ==================== */

static VOID FspRingCompleteReadIrp(
    FSP_RING_SESSION *Session,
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
        InterlockedIncrement64(&Session->InvalidCqeDropped);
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

static VOID FspRingCompleteWriteOrQueryIrp(
    FSP_RING_SESSION *Session,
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

    if (FspFsctlTransactWriteKind == Entry->ExpectedKind && NT_SUCCESS(Status))
    {
        if (0 == (LocalCqe->Flags & FSP_RING_CQE_FLAG_HAS_FILE_INFO) ||
            LocalCqe->BytesTransferred > Entry->ExpectedLength ||
            LocalCqe->BytesTransferred != LocalCqe->IoStatus.Information)
        {
            InterlockedIncrement64(&Session->InvalidCqeDropped);
            Status = STATUS_INTERNAL_ERROR;
        }
    }
    else if (FspFsctlTransactQueryInformationKind == Entry->ExpectedKind && NT_SUCCESS(Status))
    {
        /* RINGPOC-05：成功 QueryInfo 必带 HAS_FILE_INFO 且 BytesTransferred/Information == 0 */
        if (0 == (LocalCqe->Flags & FSP_RING_CQE_FLAG_HAS_FILE_INFO) ||
            0 != LocalCqe->BytesTransferred ||
            0 != LocalCqe->IoStatus.Information)
        {
            InterlockedIncrement64(&Session->InvalidCqeDropped);
            Status = STATUS_INTERNAL_ERROR;
        }
    }

    RtlZeroMemory(LocalRspBytes, sizeof(LocalRspBytes));
    LocalRsp->Version = 0;
    LocalRsp->Size = (UINT16)sizeof(FSP_FSCTL_TRANSACT_RSP);
    LocalRsp->Kind = Entry->ExpectedKind;
    LocalRsp->Hint = (UINT64)(UINT_PTR)Irp;
    LocalRsp->IoStatus.Status = (UINT32)Status;
    LocalRsp->IoStatus.Information = NT_SUCCESS(Status) ? LocalCqe->IoStatus.Information : 0;

    if (NT_SUCCESS(Status))
    {
        if (FspFsctlTransactWriteKind == Entry->ExpectedKind)
            RtlCopyMemory(&LocalRsp->Rsp.Write.FileInfo,
                &LocalCqe->Op.Write.FileInfo, sizeof(FSP_FSCTL_FILE_INFO));
        else if (FspFsctlTransactQueryInformationKind == Entry->ExpectedKind)
            RtlCopyMemory(&LocalRsp->Rsp.QueryInformation.FileInfo,
                &LocalCqe->Op.QueryInformation.FileInfo, sizeof(FSP_FSCTL_FILE_INFO));
    }

    FspIopDispatchComplete(Irp, LocalRsp);
}

static ULONG FspRingDrainCqOnce(FSP_RING_SESSION *Session)
{
    ULONG Processed = 0;
    UINT32 rawCqTail = (UINT32)ReadAcquire(&Session->Header->CqTail);
    UINT32 cqHead = Session->LocalCqHead;

    /* 游标单调防倒退校验（统一无符号 UINT32 模运算，RINGPOC-05）：
     * (CqTail - LastSeenCqTail) <= (CqCapacity - (LastSeenCqTail - CqHead)) */
    UINT32 cqDelta = rawCqTail - Session->LastSeenCqTail;
    UINT32 alreadyUnconsumed = Session->LastSeenCqTail - cqHead;
    UINT32 maxAdvance = (alreadyUnconsumed <= Session->CqCapacity) ?
        (Session->CqCapacity - alreadyUnconsumed) : 0U;

    if (cqDelta <= maxAdvance)
    {
        Session->LastSeenCqTail = rawCqTail;
    }
    else
    {
        /* 非法/倒退 CqTail：进入有界故障态退出泵并终结在途 IRP，杜绝等待谓词空转（RINGPOC-05） */
        InterlockedIncrement64(&Session->InvalidCqeDropped);
        FspRingEnterFaulted(Session);
        return 0;
    }

    UINT32 Available = Session->LastSeenCqTail - cqHead;
    if (0 == Available)
        return 0;

    FsRtlEnterFileSystem();

    while (Processed < Available)
    {
        FSP_RING_CQE LocalCqe;
        UINT32 cqIdx = cqHead & Session->CqMask;

        /* 整条单次复制到内核栈，绝不对共享内存二次读取（RING-01） */
        RtlCopyMemory(&LocalCqe, &Session->CqEntries[cqIdx], sizeof(LocalCqe));

        cqHead++;
        Session->LocalCqHead = cqHead;
        WriteRelease(&Session->Header->CqHead, (LONG)cqHead);
        Processed++;

        /* 校验所有基础与操作体保留位为 0 且 Kind 合法（RINGPOC-05） */
        if (!FspRingValidateCqeLayout(&LocalCqe))
        {
            InterlockedIncrement64(&Session->InvalidCqeDropped);
            continue;
        }

        UINT32 cqeEpoch = FspRingRequestIdEpoch(LocalCqe.RequestId);
        UINT32 cqeGen = FspRingRequestIdGeneration(LocalCqe.RequestId);
        UINT32 slotIdx = FspRingRequestIdSlot(LocalCqe.RequestId);

        if (cqeEpoch != Session->Epoch || 0 == cqeGen || slotIdx >= Session->MaxInflight)
        {
            InterlockedIncrement64(&Session->InvalidCqeDropped);
            continue;
        }

        FSP_RING_INFLIGHT_ENTRY *Entry = &Session->Inflight[slotIdx];
        LONG expectedSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_INFLIGHT, cqeGen);
        LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, cqeGen);

        /* 单字原子 CAS 同时验证 Generation 匹配并夺取唯一终结权（RING-02） */
        LONG prevSg = InterlockedCompareExchange(&Entry->StateAndGen, completingSg, expectedSg);
        if (prevSg != expectedSg)
        {
            /* RINGPOC-02 & RINGPOC-05：处理取消过渡态 CANCELING 与等待归槽态 CANCELED_WAIT_CQE */
            LONG cancelingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING, cqeGen);
            LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, cqeGen);

            if (prevSg == cancelingSg)
            {
                if (LocalCqe.Kind != Entry->ExpectedKind)
                {
                    InterlockedIncrement64(&Session->InvalidCqeDropped);
                    continue;
                }
                /* 取消方仍在独占摘取/完成 IRP：写入代际绑定标志 CqeReturnedGen = cqeGen，绝不提前归槽 */
                InterlockedExchange(&Entry->CqeReturnedGen, (LONG)cqeGen);
                KeMemoryBarrier();
                /* 若取消方恰好刚迁到 CANCELED_WAIT_CQE，竞争唯一归槽权（不在非赢家侧覆盖 CqeReturnedGen） */
                if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
                    FspRingReleaseEntryAndSlot(Session, Entry);
                continue;
            }

            if (prevSg == canceledWaitSg)
            {
                if (LocalCqe.Kind != Entry->ExpectedKind)
                {
                    InterlockedIncrement64(&Session->InvalidCqeDropped);
                    continue;
                }
                if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
                    FspRingReleaseEntryAndSlot(Session, Entry);
                continue;
            }

            InterlockedIncrement64(&Session->StaleCqeDropped);
            continue;
        }

        PIRP Irp = Entry->Irp;
        Entry->Irp = 0;
        InterlockedDecrement(&Session->ActiveInflight);

        if (0 != Irp)
        {
            IoSetTopLevelIrp(Irp);
            if (LocalCqe.Kind != Entry->ExpectedKind)
            {
                InterlockedIncrement64(&Session->InvalidCqeDropped);
                Irp->IoStatus.Information = 0;
                FspIopCompleteIrp(Irp, STATUS_INTERNAL_ERROR);
            }
            else if (FspFsctlTransactReadKind == Entry->ExpectedKind)
            {
                FspRingCompleteReadIrp(Session, Irp, Entry, &LocalCqe);
                InterlockedIncrement64(&Session->RingCompletions);
            }
            else
            {
                FspRingCompleteWriteOrQueryIrp(Session, Irp, Entry, &LocalCqe);
                InterlockedIncrement64(&Session->RingCompletions);
            }
            IoSetTopLevelIrp(0);
        }

        /* 数据槽仅在 IRP 完成（且 Read 数据已拷回）之后才归还空闲池（RING-02） */
        FspRingReleaseEntryAndSlot(Session, Entry);
    }

    FsRtlExitFileSystem();
    return Processed;
}

/* 泵线程顺手排空因 QueryInfo 锁冲突投递到 Ioq->RetriedIoCsq 的 IRP */
static ULONG FspRingDrainRetriedIoq(FSP_RING_SESSION *Session)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
    ULONG Count = FspIoqRetriedIrpCount(Ext->Ioq);
    ULONG Done = 0;
    PIRP FirstReposted = 0;

    if (0 == Count)
        return 0;

    FsRtlEnterFileSystem();
    while (0 < Count--)
    {
        PIRP RetriedIrp = FspIoqNextCompleteIrp(Ext->Ioq, FirstReposted);
        if (0 == RetriedIrp)
            break;

        IoSetTopLevelIrp(RetriedIrp);
        FSP_FSCTL_TRANSACT_RSP *Rsp = FspIopIrpResponse(RetriedIrp);
        NTSTATUS Status = FspIopDispatchComplete(RetriedIrp, Rsp);
        IoSetTopLevelIrp(0);
        Done++;
        if (STATUS_PENDING == Status && 0 == FirstReposted)
            FirstReposted = RetriedIrp;
    }
    FsRtlExitFileSystem();
    return Done;
}

/* 从回压队列补发 SQE */
static ULONG FspRingPumpBackpressure(FSP_RING_SESSION *Session)
{
    ULONG Published = 0;

    while (FSP_RING_STATE_ACTIVE == ReadAcquire(&Session->State) &&
           0 < InterlockedCompareExchange(&Session->BackpressureCount, 0, 0))
    {
        PIRP Irp = IoCsqRemoveNextIrp(&Session->BackpressureCsq, 0);
        if (0 == Irp)
            break;

        FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
        NTSTATUS Status = FspRingPublishIrpInternal(Session, Irp, Request, TRUE);
        if (STATUS_SUCCESS == Status)
        {
            Published++;
            continue;
        }

        if (STATUS_RETRY == Status)
        {
            /* 槽位/SQ 仍满，放回回压队列头部（或尾部）并跳出本轮等待更多 CQE 完成 */
            if (!NT_SUCCESS(IoCsqInsertIrpEx(&Session->BackpressureCsq, Irp, 0, 0)))
                FspIopCompleteCanceledIrp(Irp);
            break;
        }

        /* 已进入 Draining 或出现不可恢复错误 -> 唯一终结该 IRP */
        if (STATUS_CANCELLED == Status)
            FspIopCompleteCanceledIrp(Irp);
        else
        {
            FsRtlEnterFileSystem();
            IoSetTopLevelIrp(Irp);
            FspIopCompleteIrp(Irp, Status);
            IoSetTopLevelIrp(0);
            FsRtlExitFileSystem();
        }
    }

    return Published;
}

/* 幂等排空与取消全部在途及回压 IRP（RING-02 / RING-03） */
static VOID FspRingDrainAndCancelIrps(FSP_RING_SESSION *Session, BOOLEAN CancelAll)
{
    KIRQL Irql;

    /* 保持 FAULTED 状态不被覆盖为 DRAINING（仅从 ACTIVE 迁至 DRAINING） */
    InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
    if (0 != Session->Header)
        InterlockedCompareExchange(&Session->Header->KernelState, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
    FspRingWakeUserIfNeeded(Session, TRUE);

    /* 确保 PublishRundown 只等待一次，其他并发调用方等待 RundownDoneEvent */
    if (0 == InterlockedCompareExchange(&Session->RundownOnce, 1, 0))
    {
        ExWaitForRundownProtectionRelease(&Session->PublishRundown);
        KeSetEvent(&Session->RundownDoneEvent, IO_NO_INCREMENT, FALSE);
    }
    else
    {
        KeWaitForSingleObject(&Session->RundownDoneEvent, Executive, KernelMode, FALSE, 0);
    }

    /* 停止回压队列并取消其中全部尚未发布的 IRP */
    KeAcquireSpinLock(&Session->BackpressureLock, &Irql);
    Session->BackpressureStopped = TRUE;
    KeReleaseSpinLock(&Session->BackpressureLock, Irql);

    PIRP BpIrp;
    while (0 != (BpIrp = IoCsqRemoveNextIrp(&Session->BackpressureCsq, 0)))
    {
        InterlockedIncrement64(&Session->RingCancelled);
        FspIopCompleteCanceledIrp(BpIrp);
    }

    if (!CancelAll || 0 == Session->Inflight)
        return;

    /* 遍历 Inflight 数组，使用单字 CAS 竞争唯一终结权取消全部残留 IRP，并回收 CANCELED_WAIT_CQE 槽位 */
    for (UINT32 i = 0; i < Session->MaxInflight; i++)
    {
        FSP_RING_INFLIGHT_ENTRY *Entry = &Session->Inflight[i];
        LONG curSg = InterlockedCompareExchange(&Entry->StateAndGen, 0, 0);
        UINT32 st = FSP_RING_GET_STATE(curSg);
        UINT32 gen = FSP_RING_GET_GEN(curSg);
        LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, gen);

        if (FSP_RING_ENTRY_INFLIGHT == st)
        {
            if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, curSg) != curSg)
                continue;

            PIRP Irp = Entry->Irp;
            Entry->Irp = 0;
            InterlockedDecrement(&Session->ActiveInflight);

            if (0 != Irp)
            {
                InterlockedIncrement64(&Session->RingCancelled);
                FspIopCompleteCanceledIrp(Irp);
            }

            FspRingReleaseEntryAndSlot(Session, Entry);
        }
        else if (FSP_RING_ENTRY_CANCELED_WAIT_CQE == st || FSP_RING_ENTRY_CANCELING == st)
        {
            if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, curSg) == curSg)
                FspRingReleaseEntryAndSlot(Session, Entry);
        }
    }

    FspRingMirrorStats(Session);
}

/* ==================== 异步清理工作项（嵌入式零分配，处理进程强杀或故障退出） ==================== */

static VOID FspRingAsyncCleanupWork(PVOID Context)
{
    FSP_RING_SESSION *TargetSession = (FSP_RING_SESSION *)Context;
    PDEVICE_OBJECT FsvolDeviceObject = TargetSession->FsvolDeviceObject;

    /* 通过统一的 RingLock 原子摘取路径销毁该会话，保证单次释放且绝不与泵线程自死锁 */
    FspRingVolumeDetachInternal(FsvolDeviceObject, TargetSession, TRUE, 0);

    /* 归还工作项持有的独立 SessionRefCount 与 FsvolDeviceObject 引用，杜绝与并发 DETACH 的 UAF */
    FspRingSessionRelease(TargetSession);
    FspDeviceDereference(FsvolDeviceObject);
}

/* ==================== 内核 SPSC 泵线程 ==================== */

static VOID FspRingKernelPumpThread(PVOID Context)
{
    FSP_RING_SESSION *Session = (FSP_RING_SESSION *)Context;
    PVOID WaitObjects[3];
    WaitObjects[0] = Session->KernelDoorbellEvent;
    WaitObjects[1] = &Session->KernelInternalEvent;
    WaitObjects[2] = Session->OwnerProcess;

    for (;;)
    {
        /* 检查守护进程是否已死亡或会话已触发非法游标故障态 */
        BOOLEAN ProcDead = (STATUS_PENDING != PsGetProcessExitStatus(Session->OwnerProcess));
        BOOLEAN IsFaulted = (0 != InterlockedCompareExchange(&Session->Faulted, 0, 0));
        if (ProcDead || IsFaulted)
        {
            if (ProcDead)
                InterlockedExchange(&Session->ProcessExited, 1);

            /* 保持 FAULTED 状态并唯一终结全部在途与回压 IRP */
            FspRingDrainAndCancelIrps(Session, TRUE);

            if (ProcDead)
            {
                /* 属主进程已终止：同步停止同卷传统 IOQ 并排队嵌入式异步清理立即回收映射与池 */
                FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(Session->FsvolDeviceObject);
                FspIoqStop(Ext->Ioq, TRUE);
                FspRingQueueAsyncCleanup(Session);
            }
            /* 若属主进程仍存活且为 FAULTED：绝不单方面解映射仍在被用户泵访问的用户视图！
             * 保持 KernelState=FAULTED 唤醒用户泵退出，由显式 FSP_IOCTL_RING_DETACH 或句柄关闭安全解绑。 */
            break;
        }

        ULONG Work = 0;
        Work += FspRingDrainCqOnce(Session);
        if (0 != InterlockedCompareExchange(&Session->Faulted, 0, 0))
            continue; /* 立即在顶部进入有界故障退出路径 */

        Work += FspRingPumpBackpressure(Session);
        Work += FspRingDrainRetriedIoq(Session);

        if (0 != Work)
        {
            /* 刚处理完有效流量时执行极短跨核缓存行传播微自旋，不消耗轻载 CPU */
            BOOLEAN MoreWork = FALSE;
            for (UINT32 Spin = 0; Spin < FSP_RING_SHORT_SPIN_ITERS; Spin++)
            {
                if (Session->LocalCqHead != (UINT32)ReadAcquire(&Session->Header->CqTail) ||
                    0 != InterlockedCompareExchange(&Session->StopRequested, 0, 0) ||
                    0 != InterlockedCompareExchange(&Session->Faulted, 0, 0))
                {
                    MoreWork = TRUE;
                    break;
                }
                YieldProcessor();
            }
            if (MoreWork)
                continue;
        }

        if (0 != InterlockedCompareExchange(&Session->StopRequested, 0, 0))
        {
            /* 退出前做最后一次 CQ 收割 */
            FspRingDrainCqOnce(Session);
            FspRingDrainRetriedIoq(Session);
            break;
        }

        FspRingMirrorStats(Session);

        /* 严格双边屏障睡眠协议（RING-04）：置标志 -> MemoryBarrier -> 复查谓词 -> Wait */
        InterlockedExchange(&Session->Header->KernelNeedsWakeup, 1);
        KeMemoryBarrier();

        BOOLEAN HasPending =
            (Session->LocalCqHead != (UINT32)ReadAcquire(&Session->Header->CqTail)) ||
            (0 != InterlockedCompareExchange(&Session->StopRequested, 0, 0)) ||
            (0 != InterlockedCompareExchange(&Session->Faulted, 0, 0)) ||
            (STATUS_PENDING != PsGetProcessExitStatus(Session->OwnerProcess)) ||
            (0 < FspIoqRetriedIrpCount(FspFsvolDeviceExtension(Session->FsvolDeviceObject)->Ioq));

        if (!HasPending &&
            FSP_RING_STATE_ACTIVE == ReadAcquire(&Session->State) &&
            0 == InterlockedCompareExchange(&Session->ActiveInflight, 0, 0) &&
            0 < InterlockedCompareExchange(&Session->BackpressureCount, 0, 0))
        {
            /* 全部在途已完成，所有数据槽必全空闲，立即唤醒续发回压队列 */
            HasPending = TRUE;
        }

        if (HasPending)
        {
            InterlockedExchange(&Session->Header->KernelNeedsWakeup, 0);
            continue;
        }

        NTSTATUS WaitStatus = KeWaitForMultipleObjects(
            3, WaitObjects, WaitAny, Executive, KernelMode, FALSE, 0, 0);

        InterlockedExchange(&Session->Header->KernelNeedsWakeup, 0);

        if (STATUS_WAIT_2 == WaitStatus)
            continue; /* 下一轮顶部立即进入 OwnerProcess 退出清理 */
    }

    FspRingMirrorStats(Session);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ==================== 会话销毁（仅由唯一摘取者调用，PASSIVE_LEVEL） ==================== */

static VOID FspRingDestroySession(FSP_RING_SESSION *Session, FSP_RING_STATS *OutFinalStats)
{
    /* 1. 严格停机顺序：保留 FAULTED 不被覆盖，仅从 ACTIVE 迁至 DRAINING 并唤醒用户与内核泵 */
    InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
    if (0 != Session->Header)
        InterlockedCompareExchange(&Session->Header->KernelState, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
    FspRingWakeUserIfNeeded(Session, TRUE);
    KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);

    /* 2. 若守护进程仍存活且泵线程在运行，先冲刷已交付 CQE（最多等待 100ms 直到 ActiveInflight 归零） */
    if (0 != Session->PumpThreadObject &&
        0 == InterlockedCompareExchange(&Session->ProcessExited, 0, 0) &&
        0 != Session->OwnerProcess &&
        STATUS_PENDING == PsGetProcessExitStatus(Session->OwnerProcess))
    {
        for (UINT32 i = 0; i < 100; i++)
        {
            if (0 == InterlockedCompareExchange(&Session->ActiveInflight, 0, 0))
                break;
            KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
            LARGE_INTEGER Delay;
            Delay.QuadPart = -10000LL; /* 1 ms */
            KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        }
    }

    /* 3. 关闭 PublishRundown，确保绝不再有新发布者进入，再停止并等待内核泵线程彻底退出 */
    FspRingDrainAndCancelIrps(Session, FALSE);

    InterlockedExchange(&Session->StopRequested, 1);
    KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
    if (0 != Session->PumpThreadObject)
    {
        KeWaitForSingleObject(Session->PumpThreadObject, Executive, KernelMode, FALSE, 0);
        ObDereferenceObject(Session->PumpThreadObject);
        Session->PumpThreadObject = 0;
    }

    /* 4. 终结全部剩余 IRP 并回收所有槽位（含 CANCELED_WAIT_CQE），随后采集权威最终统计 */
    FspRingDrainAndCancelIrps(Session, TRUE);

    if (0 != OutFinalStats)
        FspRingSnapshotStats(Session, OutFinalStats);

    /* 3. 安全解绑用户态视图（仅在 OwnerProcess 仍存活时经公开 ZwUnmapViewOfSection 解映射） */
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

    /* 4. 按严格逆序释放锁定 MDL、内核系统视图与 Section 对象 */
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

    /* 5. 释放事件对象与进程对象 */
    if (0 != Session->UserWakeEvent)
    {
        ObDereferenceObject(Session->UserWakeEvent);
        Session->UserWakeEvent = 0;
    }
    if (0 != Session->KernelDoorbellEvent)
    {
        ObDereferenceObject(Session->KernelDoorbellEvent);
        Session->KernelDoorbellEvent = 0;
    }
    if (0 != Session->OwnerProcess)
    {
        ObDereferenceObject(Session->OwnerProcess);
        Session->OwnerProcess = 0;
    }

    /* 6. 释放卷持有的 SessionRefCount（待任何排队中的异步清理工作项一并释放后才真正 FspFree） */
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
        FspRingVolumeDetachInternal(FsvolDeviceObject, 0, TRUE, 0);
        return;
    }

    /* STOP0：通过卷级自旋锁原子获取 rundown 引用，安全通知 Draining 并唤醒用户态（RINGPOC-01） */
    FSP_RING_SESSION *Session = FspRingAcquireSessionRef(Ext);
    if (0 != Session)
    {
        InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
        if (0 != Session->Header)
            InterlockedCompareExchange(&Session->Header->KernelState, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
        FspRingWakeUserIfNeeded(Session, TRUE);
        KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
        ExReleaseRundownProtection(&Session->PublishRundown);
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
    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    FSP_RING_SESSION *Session = Ext->RingSession;
    if (0 != Session && (0 == TargetSession || Session == (FSP_RING_SESSION *)TargetSession))
        Ext->RingSession = 0;
    else
        Session = 0;
    KeReleaseSpinLock(&Ext->RingLock, Irql);

    if (0 != Session)
        FspRingDestroySession(Session, OutFinalStats);
}

VOID FspRingVolumeDetach(PDEVICE_OBJECT FsvolDeviceObject, BOOLEAN CancelIrps)
{
    FspRingVolumeDetachInternal(FsvolDeviceObject, 0, CancelIrps, 0);
}

/* ==================== 控制面 IOCTL 实现 ==================== */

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
        FSP_RING_CAP_DIAG_COUNTERS;
    Caps->MaxQueues = 1;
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

    /* 仅允许创建该卷的控制句柄拥有进程附着（RING-03） */
    if (0 != Ext->VolumeOwnerProcessId && PsGetCurrentProcessId() != Ext->VolumeOwnerProcessId)
        return STATUS_ACCESS_DENIED;

    FSP_RING_ATTACH_IN In;
    RtlCopyMemory(&In, Irp->AssociatedIrp.SystemBuffer, sizeof(In));

    if (FSP_RING_PROTOCOL_VERSION != In.Version)
        return STATUS_REVISION_MISMATCH;
    if (0 != In.Flags)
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
    if (0 == In.UserWakeEventHandle || 0 == In.KernelDoorbellEventHandle)
        return STATUS_INVALID_HANDLE;

    /* 计算页对齐 Section 偏移表（防整数溢出） */
    SIZE_T SqBytes = 0, CqBytes = 0, SmallBytes = 0, LargeBytes = 0;
    SIZE_T SqOffset = FSP_RING_PAGE_SIZE;
    SIZE_T CqOffset = 0, SmallOffset = 0, LargeOffset = 0, TotalSize = 0;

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
        !NT_SUCCESS(RtlSizeTAdd(LargeOffset, LargeBytes, &TotalSize)))
        return STATUS_INTEGER_OVERFLOW;

    if (TotalSize > (256ULL * 1024ULL * 1024ULL)) /* 上限保护 256 MiB */
        return STATUS_INSUFFICIENT_RESOURCES;

    if (!FspDeviceReference(FsvolDeviceObject))
        return STATUS_CANCELLED;

    NTSTATUS Status = STATUS_SUCCESS;
    FSP_RING_SESSION *Session = 0;
    HANDLE SectionHandle = 0;
    HANDLE ThreadHandle = 0;
    BOOLEAN DeviceRefTransferred = FALSE;
    BOOLEAN AttachingReserved = FALSE;
    UINT32 NextEpoch = 0;
    KIRQL Irql;

    /* RINGPOC-03：仅在短自旋锁内检查并预约 RingAttaching，立刻释放锁回到 PASSIVE_LEVEL 执行所有 WDK DDI！ */
    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    if (Ext->VolumeDeleted || FspIoqStopped(Ext->Ioq))
    {
        Status = STATUS_CANCELLED;
    }
    else if (0 != Ext->RingSession || Ext->RingAttaching)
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

    ExInitializeRundownProtection(&Session->PublishRundown);
    KeInitializeEvent(&Session->RundownDoneEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Session->KernelInternalEvent, SynchronizationEvent, FALSE);
    ExInitializeFastMutex(&Session->SqLock);
    KeInitializeSpinLock(&Session->PoolLock);
    KeInitializeSpinLock(&Session->BackpressureLock);
    InitializeListHead(&Session->BackpressureList);
    IoCsqInitializeEx(&Session->BackpressureCsq,
        FspRingBpInsertIrpEx,
        FspRingBpRemoveIrp,
        FspRingBpPeekNextIrp,
        FspRingBpAcquireLock,
        FspRingBpReleaseLock,
        FspRingBpCompleteCanceledIrp);

    /* 在 PASSIVE_LEVEL 锁外捕获最小权限自动复位事件对象（RING-03 / RINGPOC-03） */
    Status = ObReferenceObjectByHandle(
        (HANDLE)(UINT_PTR)In.UserWakeEventHandle,
        EVENT_MODIFY_STATE,
        *ExEventObjectType,
        UserMode,
        (PVOID *)&Session->UserWakeEvent,
        0);
    if (!NT_SUCCESS(Status))
        goto fail_passive;
    if (SynchronizationEvent != Session->UserWakeEvent->Header.Type)
    {
        Status = STATUS_INVALID_PARAMETER;
        goto fail_passive;
    }

    Status = ObReferenceObjectByHandle(
        (HANDLE)(UINT_PTR)In.KernelDoorbellEventHandle,
        SYNCHRONIZE,
        *ExEventObjectType,
        UserMode,
        (PVOID *)&Session->KernelDoorbellEvent,
        0);
    if (!NT_SUCCESS(Status))
        goto fail_passive;
    if (SynchronizationEvent != Session->KernelDoorbellEvent->Header.Type)
    {
        Status = STATUS_INVALID_PARAMETER;
        goto fail_passive;
    }

    /* 分配内核私有 Inflight 表与 O(1) 空闲栈 */
    UINT32 MaxInflight = SqDepth;
    Session->MaxInflight = MaxInflight;
    Session->Inflight = (FSP_RING_INFLIGHT_ENTRY *)FspAllocNonPaged(
        sizeof(FSP_RING_INFLIGHT_ENTRY) * MaxInflight);
    Session->FreeInflightStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * MaxInflight);
    Session->FreeSmallStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * SmallSlots);
    Session->FreeLargeStack = (UINT32 *)FspAllocNonPaged(sizeof(UINT32) * LargeSlots);
    if (0 == Session->Inflight || 0 == Session->FreeInflightStack ||
        0 == Session->FreeSmallStack || 0 == Session->FreeLargeStack)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_passive;
    }

    RtlZeroMemory(Session->Inflight, sizeof(FSP_RING_INFLIGHT_ENTRY) * MaxInflight);
    for (UINT32 i = 0; i < MaxInflight; i++)
    {
        Session->Inflight[i].SlotIndex = i;
        Session->Inflight[i].Generation = 0;
        Session->Inflight[i].DataSlotId = FSP_RING_SLOT_NONE;
        Session->Inflight[i].StateAndGen = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_FREE, 0);
        Session->FreeInflightStack[i] = MaxInflight - 1U - i;
    }
    Session->FreeInflightTop = MaxInflight;

    for (UINT32 i = 0; i < SmallSlots; i++)
        Session->FreeSmallStack[i] = SmallSlots - 1U - i;
    Session->FreeSmallTop = SmallSlots;

    for (UINT32 i = 0; i < LargeSlots; i++)
        Session->FreeLargeStack[i] = LargeSlots - 1U - i;
    Session->FreeLargeTop = LargeSlots;

    /* 在 PASSIVE_LEVEL 锁外创建单一驱动自有 PAGE_READWRITE Section（RING-03 / RING-12 / RINGPOC-03） */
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

    /* 锁定 Section 物理页并以 MdlMappingNoExecute 获取常驻内核系统地址（HVCI 合规） */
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

    /* 先将整块共享区清零再映射至用户态，杜绝任何内核信息泄露 */
    RtlZeroMemory(Session->KernelViewBase, TotalSize);

    /* 填充内核私有权威元数据与共享区 Header */
    Session->Epoch = NextEpoch;
    Session->SectionSize = TotalSize;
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

    Session->Header = (FSP_RING_QUEUE_HEADER *)((PUINT8)Session->KernelViewBase + Session->HeaderOffset);
    Session->SharedStats = (FSP_RING_STATS *)((PUINT8)Session->KernelViewBase + Session->StatsOffset);
    Session->SqEntries = (FSP_RING_SQE *)((PUINT8)Session->KernelViewBase + Session->SqOffset);
    Session->CqEntries = (FSP_RING_CQE *)((PUINT8)Session->KernelViewBase + Session->CqOffset);

    Session->Header->Magic = FSP_RING_MAGIC;
    Session->Header->Version = FSP_RING_PROTOCOL_VERSION;
    Session->Header->QueueId = 0;
    Session->Header->SqCapacity = SqDepth;
    Session->Header->SqMask = SqDepth - 1U;
    Session->Header->CqCapacity = CqDepth;
    Session->Header->CqMask = CqDepth - 1U;
    Session->Header->SmallSlotCount = SmallSlots;
    Session->Header->SmallSlotSize = FSP_RING_SMALL_SLOT_SIZE;
    Session->Header->LargeSlotCount = LargeSlots;
    Session->Header->LargeSlotSize = FSP_RING_LARGE_SLOT_SIZE;
    Session->Header->Epoch = Session->Epoch;
    Session->Header->KernelState = FSP_RING_STATE_ACTIVE;
    Session->Header->UserState = FSP_RING_USER_INIT;
    Session->State = FSP_RING_STATE_ACTIVE;

    /* 映射共享 Section 至当前用户态文件系统进程（PAGE_READWRITE, ViewUnmap） */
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

    /* 启动单一内核 SPSC 泵线程 */
    Status = PsCreateSystemThread(
        &ThreadHandle,
        THREAD_ALL_ACCESS,
        0,
        0,
        0,
        FspRingKernelPumpThread,
        Session);
    if (!NT_SUCCESS(Status))
        goto fail_passive;

    Status = ObReferenceObjectByHandle(
        ThreadHandle,
        SYNCHRONIZE,
        *PsThreadType,
        KernelMode,
        (PVOID *)&Session->PumpThreadObject,
        0);
    if (!NT_SUCCESS(Status))
    {
        InterlockedExchange(&Session->StopRequested, 1);
        KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(ThreadHandle, FALSE, 0);
        ZwClose(ThreadHandle);
        ThreadHandle = 0;
        goto fail_passive;
    }
    ZwClose(ThreadHandle);
    ThreadHandle = 0;

    /* RINGPOC-01：先完整填好返回结构体，再在短自旋锁下发布 RingSession，杜绝发布后访问已释放 Session */
    FSP_RING_ATTACH_OUT LocalOut;
    RtlZeroMemory(&LocalOut, sizeof(LocalOut));
    LocalOut.Version = FSP_RING_PROTOCOL_VERSION;
    LocalOut.Epoch = Session->Epoch;
    LocalOut.SectionSize = TotalSize;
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

    KeAcquireSpinLock(&Ext->RingLock, &Irql);
    if (Ext->VolumeDeleted || FspIoqStopped(Ext->Ioq))
    {
        Ext->RingAttaching = FALSE;
        AttachingReserved = FALSE;
        Status = STATUS_CANCELLED;
    }
    else
    {
        Ext->RingSession = Session;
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

    if (AttachingReserved)
    {
        KeAcquireSpinLock(&Ext->RingLock, &Irql);
        Ext->RingAttaching = FALSE;
        KeReleaseSpinLock(&Ext->RingLock, Irql);
    }

    if (0 != Session)
        FspRingDestroySession(Session, 0);
    else if (!DeviceRefTransferred)
        FspDeviceDereference(FsvolDeviceObject);

    return Status;
}

static NTSTATUS FspRingIoctlDoorbell(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!Ext->InitDoneRing)
        return STATUS_INVALID_DEVICE_STATE;

    UINT32 Flags = FSP_RING_DOORBELL_FLAG_WAKE;
    if (IrpSp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(FSP_RING_DOORBELL_IN))
    {
        const FSP_RING_DOORBELL_IN *In = (const FSP_RING_DOORBELL_IN *)Irp->AssociatedIrp.SystemBuffer;
        Flags = In->Flags;
    }

    /* RINGPOC-01：卷级自旋锁原子化取会话指针 + 取 rundown 引用 */
    FSP_RING_SESSION *Session = FspRingAcquireSessionRef(Ext);
    if (0 == Session)
        return STATUS_DEVICE_NOT_CONNECTED;

    InterlockedIncrement64(&Session->DoorbellCalls);

    /* 两阶段优雅停机阶段 1 —— 置 DRAINING（保留 FAULTED）、同步等待 SqLock 临界区清空新 SQE 发布，再唤醒用户泵 */
    if (0 != (Flags & FSP_RING_DOORBELL_FLAG_BEGIN_DRAIN))
    {
        InterlockedCompareExchange(&Session->State, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
        if (0 != Session->Header)
            InterlockedCompareExchange(&Session->Header->KernelState, FSP_RING_STATE_DRAINING, FSP_RING_STATE_ACTIVE);
        /* 同步等待任何已进入 SqLock 准备写 SQE 的发布者退出；此后绝不再有新 SQE 写入 */
        ExAcquireFastMutex(&Session->SqLock);
        ExReleaseFastMutex(&Session->SqLock);
        FspRingWakeUserIfNeeded(Session, TRUE);
        KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
    }

    if (0 != (Flags & FSP_RING_DOORBELL_FLAG_CANCEL_OLDEST))
    {
        /* RINGPOC-02：取消方先原子 CAS 进入 CANCELING 独占过渡态，安全摘取并完成 IRP 后才开放归槽权 */
        for (UINT32 i = 0; i < Session->MaxInflight; i++)
        {
            FSP_RING_INFLIGHT_ENTRY *Entry = &Session->Inflight[i];
            LONG curSg = InterlockedCompareExchange(&Entry->StateAndGen, 0, 0);
            if (FSP_RING_ENTRY_INFLIGHT != FSP_RING_GET_STATE(curSg))
                continue;
            UINT32 gen = FSP_RING_GET_GEN(curSg);
            LONG cancelingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELING, gen);
            if (InterlockedCompareExchange(&Entry->StateAndGen, cancelingSg, curSg) == curSg)
            {
                PIRP CancelIrp = Entry->Irp;
                Entry->Irp = 0;
                InterlockedDecrement(&Session->ActiveInflight);
                if (0 != CancelIrp)
                {
                    InterlockedIncrement64(&Session->RingCancelled);
                    FspIopCompleteCanceledIrp(CancelIrp);
                }

                /* 独占阶段完成：迁至 CANCELED_WAIT_CQE；仅当 CqeReturnedGen 精确等于本代际 gen 时消费归槽（无跨代际竞争） */
                LONG canceledWaitSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_CANCELED_WAIT_CQE, gen);
                LONG completingSg = FSP_RING_MAKE_STATE_GEN(FSP_RING_ENTRY_COMPLETING, gen);
                InterlockedExchange(&Entry->StateAndGen, canceledWaitSg);
                KeMemoryBarrier();
                if (InterlockedCompareExchange(&Entry->CqeReturnedGen, 0, (LONG)gen) == (LONG)gen)
                {
                    if (InterlockedCompareExchange(&Entry->StateAndGen, completingSg, canceledWaitSg) == canceledWaitSg)
                        FspRingReleaseEntryAndSlot(Session, Entry);
                }
                break;
            }
        }
    }
    if (0 != (Flags & (FSP_RING_DOORBELL_FLAG_WAKE | FSP_RING_DOORBELL_FLAG_DRAIN_CQ)))
    {
        InterlockedIncrement64(&Session->KernelWakeupsSignaled);
        KeSetEvent(&Session->KernelInternalEvent, IO_NO_INCREMENT, FALSE);
    }

    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(FSP_RING_DOORBELL_OUT))
    {
        FSP_RING_DOORBELL_OUT *Out = (FSP_RING_DOORBELL_OUT *)Irp->AssociatedIrp.SystemBuffer;
        RtlZeroMemory(Out, sizeof(*Out));
        Out->KernelState = ReadAcquire(&Session->State);
        FspRingSnapshotStats(Session, &Out->Stats);
        Irp->IoStatus.Information = sizeof(*Out);
    }
    else
    {
        Irp->IoStatus.Information = 0;
    }

    ExReleaseRundownProtection(&Session->PublishRundown);
    return STATUS_SUCCESS;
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
