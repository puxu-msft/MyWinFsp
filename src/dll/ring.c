/**
 * @file dll/ring.c
 *
 * [长期有效] FSP-Ring v1.2 用户态多队列 SPSC 客户端（FastIo 2 跳内联完成 + 合并 WAIT_SQ）。
 * 遵循 WinFsp DLL 零 CRT 规范（仅用 MemAlloc/MemFree/Win32 API，单函数栈 < 4 KiB）。
 */

#include <dll/library.h>

#define FSP_RING_USER_CQ_BATCH_FLUSH    32U

typedef __declspec(align(64)) struct _FSP_RING_USER_QUEUE
{
    struct _FSP_RING_CLIENT *Client;
    UINT32 QueueId;
    UINT32 Pad0;

    HANDLE UserWakeEvent;
    HANDLE PumpThread;

    UINT64 QueueBaseOffset;
    UINT64 QueueEndOffset;
    FSP_RING_QUEUE_HEADER *Header;
    const FSP_RING_SQE *SqEntries;
    FSP_RING_CQE *CqEntries;

    UINT32 LocalSqHead;
    UINT32 LocalCqTail;
} FSP_RING_USER_QUEUE;

struct _FSP_RING_CLIENT
{
    FSP_FILE_SYSTEM *FileSystem;
    HANDLE VolumeHandle;

    UINT8 *UserMapping;
    SIZE_T SectionSize;
    UINT64 QueueStride;
    UINT32 Epoch;
    UINT32 QueueCount;
    UINT32 SqCapacity;
    UINT32 SqMask;
    UINT32 CqCapacity;
    UINT32 CqMask;

    const FSP_RING_STATS *SharedStats;
    BOOLEAN NeedGuard;
    BOOLEAN Attached;

    volatile LONG StopRequested;
    volatile LONG FaultInjectBadCqe;
    volatile LONG FaultInjectedDone;

    PVOID QueuesRaw;
    FSP_RING_USER_QUEUE *Queues;
};

static NTSTATUS FspRingDeviceIoControlSync(
    HANDLE VolumeHandle,
    DWORD ControlCode,
    PVOID InBuf,
    DWORD InLen,
    PVOID OutBuf,
    DWORD OutLen,
    DWORD *PBytes)
{
    HANDLE Evt = CreateEventW(0, TRUE, FALSE, 0);
    if (0 == Evt)
        return FspNtStatusFromWin32(GetLastError());

    OVERLAPPED Ov;
    memset(&Ov, 0, sizeof(Ov));
    Ov.hEvent = Evt;

    DWORD Bytes = 0;
    BOOL Ok = DeviceIoControl(VolumeHandle, ControlCode, InBuf, InLen, OutBuf, OutLen, &Bytes, &Ov);
    if (!Ok)
    {
        DWORD Err = GetLastError();
        if (ERROR_IO_PENDING == Err)
        {
            Ok = GetOverlappedResult(VolumeHandle, &Ov, &Bytes, TRUE);
            if (!Ok)
                Err = GetLastError();
        }
        if (!Ok)
        {
            CloseHandle(Evt);
            return FspNtStatusFromWin32(Err);
        }
    }

    CloseHandle(Evt);
    if (0 != PBytes)
        *PBytes = Bytes;
    return STATUS_SUCCESS;
}

/* 热路径 FastIo 门铃：与官方 FspFsctlTransact 相同（OVERLAPPED 句柄 + lpOverlapped=0，零事件对象引用，零 IRP 分配） */
static inline NTSTATUS FspRingFastDoorbellCall(
    HANDLE VolumeHandle,
    UINT32 QueueId,
    UINT32 Flags)
{
    FSP_RING_DOORBELL_IN In;
    DWORD Bytes = 0;

    In.Flags = Flags;
    In.QueueId = QueueId;
    In.TimeoutMs = 0;
    In.Reserved0 = 0;

    if (!DeviceIoControl(
        VolumeHandle,
        FSP_IOCTL_RING_DOORBELL,
        &In, sizeof(In),
        0, 0,
        &Bytes, 0))
    {
        return FspNtStatusFromWin32(GetLastError());
    }
    return STATUS_SUCCESS;
}

static inline VOID FspRingPublishCursors(FSP_RING_USER_QUEUE *Queue)
{
    WriteRelease(&Queue->Header->SqHead, (LONG)Queue->LocalSqHead);
    WriteRelease(&Queue->Header->CqTail, (LONG)Queue->LocalCqTail);
}

static BOOLEAN FspRingEnsureCqSpace(FSP_RING_USER_QUEUE *Queue, UINT32 Needed)
{
    FSP_RING_CLIENT *Client = Queue->Client;

    for (;;)
    {
        UINT32 cqHead = (UINT32)ReadAcquire(&Queue->Header->CqHead);
        UINT32 used = (UINT32)(Queue->LocalCqTail - cqHead);
        if (used <= Client->CqCapacity && (Client->CqCapacity - used) >= Needed)
            return TRUE;

        if (0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0) ||
            FSP_RING_STATE_FAULTED == ReadAcquire(&Queue->Header->KernelState) ||
            FSP_RING_STATE_DETACHED == ReadAcquire(&Queue->Header->KernelState))
            return FALSE;

        /* 同步内联冲刷已有 CQE 以腾出 CQ 空间 */
        FspRingPublishCursors(Queue);
        NTSTATUS St = FspRingFastDoorbellCall(
            Client->VolumeHandle,
            Queue->QueueId,
            FSP_RING_DOORBELL_FLAG_DRAIN_CQ);
        if (!NT_SUCCESS(St))
            return FALSE;
    }
}

static inline VOID FspRingPushCqe(FSP_RING_USER_QUEUE *Queue, const FSP_RING_CQE *Cqe)
{
    UINT32 idx = Queue->LocalCqTail & Queue->Client->CqMask;
    memcpy(&Queue->CqEntries[idx], Cqe, sizeof(*Cqe));
    Queue->LocalCqTail++;
}

static VOID FspRingInjectBadCqesOnce(FSP_RING_USER_QUEUE *Queue, const FSP_RING_CQE *ValidCqe)
{
    FSP_RING_CLIENT *Client = Queue->Client;

    if (0 == InterlockedCompareExchange(&Client->FaultInjectBadCqe, 0, 0))
        return;
    if (0 != InterlockedCompareExchange(&Client->FaultInjectedDone, 1, 0))
        return;

    /* 先同步刷出正常 CQE 使其完成，再注入 5 类坏 CQE 精确验证内核丢弃计数 */
    FspRingPublishCursors(Queue);
    (VOID)FspRingFastDoorbellCall(Client->VolumeHandle, Queue->QueueId, FSP_RING_DOORBELL_FLAG_DRAIN_CQ);

    if (!FspRingEnsureCqSpace(Queue, 5))
        return;

    UINT32 origEpoch = FspRingRequestIdEpoch(ValidCqe->RequestId);
    UINT32 origQueue = FspRingRequestIdQueue(ValidCqe->RequestId);
    UINT32 origGen = FspRingRequestIdGeneration(ValidCqe->RequestId);
    UINT32 origSlot = FspRingRequestIdSlot(ValidCqe->RequestId);

    FSP_RING_CQE Bad;

    /* 1. 越界 SlotIndex -> InvalidCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.RequestId = FspRingMakeRequestId(origEpoch, origQueue, origGen, 0xFFFEU);
    FspRingPushCqe(Queue, &Bad);

    /* 2. 错 Epoch -> InvalidCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.RequestId = FspRingMakeRequestId((origEpoch ^ 0x5555U) | 1U, origQueue, origGen, origSlot);
    FspRingPushCqe(Queue, &Bad);

    /* 3. 非零保留位 -> InvalidCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.Reserved0 = 0xDEADBEEFU;
    FspRingPushCqe(Queue, &Bad);

    /* 4. 错 Generation -> StaleCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.RequestId = FspRingMakeRequestId(origEpoch, origQueue, ((origGen ^ 0x1234U) | 1U), origSlot);
    FspRingPushCqe(Queue, &Bad);

    /* 5. 重复已完成的 RequestId -> StaleCqeDropped++（绝不重复完成 IRP） */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    FspRingPushCqe(Queue, &Bad);

    FspRingPublishCursors(Queue);
    (VOID)FspRingFastDoorbellCall(Client->VolumeHandle, Queue->QueueId, FSP_RING_DOORBELL_FLAG_DRAIN_CQ);
}

static inline PVOID FspRingResolveFileContext(
    FSP_FILE_SYSTEM *FileSystem,
    FSP_FSCTL_TRANSACT_FULL_CONTEXT *FullCtx)
{
    if (FileSystem->UmFileContextIsFullContext)
        return (PVOID)FullCtx;
    return (PVOID)(FileSystem->UmFileContextIsUserContext2 ?
        FullCtx->UserContext2 : FullCtx->UserContext);
}

static VOID FspRingExecuteSqeBody(
    FSP_RING_USER_QUEUE *Queue,
    const FSP_RING_SQE *Sqe,
    FSP_RING_CQE *OutCqe)
{
    FSP_RING_CLIENT *Client = Queue->Client;
    FSP_FILE_SYSTEM *FileSystem = Client->FileSystem;
    FSP_FSCTL_TRANSACT_FULL_CONTEXT FullCtx;
    FullCtx.UserContext = Sqe->UserContext;
    FullCtx.UserContext2 = Sqe->UserContext2;
    PVOID FileContext = FspRingResolveFileContext(FileSystem, &FullCtx);

    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG BytesTransferred = 0;

    if (FspFsctlTransactReadKind == Sqe->Kind)
    {
        UINT32 Len = Sqe->Op.Read.Length;
        UINT64 Off = Sqe->Op.Read.DataOffset;
        if (0 == FileSystem->Interface->Read)
            Status = STATUS_INVALID_DEVICE_REQUEST;
        else if (0 < Len && (Off < Queue->QueueBaseOffset || Off > Queue->QueueEndOffset ||
                             Len > Queue->QueueEndOffset - Off))
            Status = STATUS_INVALID_PARAMETER;
        else
        {
            PVOID DataPtr = (0 < Len) ? (PVOID)(Client->UserMapping + Off) : 0;
            Status = FileSystem->Interface->Read(
                FileSystem,
                FileContext,
                DataPtr,
                Sqe->Op.Read.Offset,
                Len,
                &BytesTransferred);
            if (NT_SUCCESS(Status))
            {
                OutCqe->BytesTransferred = BytesTransferred;
                OutCqe->IoStatus.Information = BytesTransferred;
            }
        }
    }
    else if (FspFsctlTransactWriteKind == Sqe->Kind)
    {
        UINT32 Len = Sqe->Op.Write.Length;
        UINT64 Off = Sqe->Op.Write.DataOffset;
        if (0 == FileSystem->Interface->Write)
            Status = STATUS_INVALID_DEVICE_REQUEST;
        else if (0 < Len && (Off < Queue->QueueBaseOffset || Off > Queue->QueueEndOffset ||
                             Len > Queue->QueueEndOffset - Off))
            Status = STATUS_INVALID_PARAMETER;
        else
        {
            PVOID DataPtr = (0 < Len) ? (PVOID)(Client->UserMapping + Off) : 0;
            Status = FileSystem->Interface->Write(
                FileSystem,
                FileContext,
                DataPtr,
                Sqe->Op.Write.Offset,
                Len,
                (UINT64)-1LL == Sqe->Op.Write.Offset,
                0 != Sqe->Op.Write.ConstrainedIo,
                &BytesTransferred,
                &OutCqe->Op.Write.FileInfo);
            if (NT_SUCCESS(Status))
            {
                OutCqe->Flags |= FSP_RING_CQE_FLAG_HAS_FILE_INFO;
                OutCqe->BytesTransferred = BytesTransferred;
                OutCqe->IoStatus.Information = BytesTransferred;
            }
        }
    }
    else if (FspFsctlTransactQueryInformationKind == Sqe->Kind)
    {
        if (0 == FileSystem->Interface->GetFileInfo)
            Status = STATUS_INVALID_DEVICE_REQUEST;
        else
        {
            Status = FileSystem->Interface->GetFileInfo(
                FileSystem,
                FileContext,
                &OutCqe->Op.QueryInformation.FileInfo);
            if (NT_SUCCESS(Status))
                OutCqe->Flags |= FSP_RING_CQE_FLAG_HAS_FILE_INFO;
        }
    }

    OutCqe->IoStatus.Status = (UINT32)Status;
}

/* 将 COARSE/自定义 EnterOperation 路径拆出为 noinline，使热路径 (!NeedGuard) 零额外栈帧分配 */
static __declspec(noinline) VOID FspRingExecuteSqeGuarded(
    FSP_RING_USER_QUEUE *Queue,
    const FSP_RING_SQE *Sqe,
    FSP_RING_CQE *OutCqe)
{
    FSP_FILE_SYSTEM *FileSystem = Queue->Client->FileSystem;
    UINT8 GuardReqBytes[sizeof(FSP_FSCTL_TRANSACT_REQ)];
    UINT8 GuardRspBytes[sizeof(FSP_FSCTL_TRANSACT_RSP)];
    FSP_FSCTL_TRANSACT_REQ *GuardReq = (FSP_FSCTL_TRANSACT_REQ *)GuardReqBytes;
    FSP_FSCTL_TRANSACT_RSP *GuardRsp = (FSP_FSCTL_TRANSACT_RSP *)GuardRspBytes;

    memset(GuardReqBytes, 0, sizeof(GuardReqBytes));
    memset(GuardRspBytes, 0, sizeof(GuardRspBytes));
    GuardReq->Size = sizeof(FSP_FSCTL_TRANSACT_REQ);
    GuardReq->Kind = Sqe->Kind;
    GuardRsp->Size = sizeof(FSP_FSCTL_TRANSACT_RSP);
    GuardRsp->Kind = Sqe->Kind;

    NTSTATUS EnterStatus = FspFileSystemEnterOperation(FileSystem, GuardReq, GuardRsp);
    if (!NT_SUCCESS(EnterStatus))
    {
        OutCqe->IoStatus.Status = (UINT32)EnterStatus;
        return;
    }

    FspRingExecuteSqeBody(Queue, Sqe, OutCqe);
    FspFileSystemLeaveOperation(FileSystem, GuardReq, GuardRsp);
}

static inline VOID FspRingExecuteSqe(
    FSP_RING_USER_QUEUE *Queue,
    const FSP_RING_SQE *Sqe,
    FSP_RING_CQE *OutCqe)
{
    memset(OutCqe, 0, sizeof(*OutCqe));
    OutCqe->RequestId = Sqe->RequestId;
    OutCqe->Kind = Sqe->Kind;

    if (!Queue->Client->NeedGuard)
        FspRingExecuteSqeBody(Queue, Sqe, OutCqe);
    else
        FspRingExecuteSqeGuarded(Queue, Sqe, OutCqe);
}

static DWORD WINAPI FspRingUserPumpThread(PVOID Param)
{
    FSP_RING_USER_QUEUE *Queue = (FSP_RING_USER_QUEUE *)Param;
    FSP_RING_CLIENT *Client = Queue->Client;

    InterlockedExchange(&Queue->Header->UserState, FSP_RING_USER_RUNNING);

    for (;;)
    {
        UINT32 sqTail = (UINT32)ReadAcquire(&Queue->Header->SqTail);
        UINT32 avail = (UINT32)(sqTail - Queue->LocalSqHead);
        if (avail > Client->SqCapacity)
            avail = Client->SqCapacity;

        if (0 < avail)
        {
            UINT32 Unflushed = 0;

            for (UINT32 i = 0; i < avail; i++)
            {
                FSP_RING_SQE LocalSqe;
                FSP_RING_CQE LocalCqe;
                UINT32 sqIdx = Queue->LocalSqHead & Client->SqMask;

                memcpy(&LocalSqe, &Queue->SqEntries[sqIdx], sizeof(LocalSqe));
                Queue->LocalSqHead++;

                FspRingExecuteSqe(Queue, &LocalSqe, &LocalCqe);

                if (!FspRingEnsureCqSpace(Queue, 1))
                    goto exit_loop;

                FspRingPushCqe(Queue, &LocalCqe);
                Unflushed++;

                if (0 != Client->FaultInjectBadCqe && 0 == Client->FaultInjectedDone)
                {
                    FspRingInjectBadCqesOnce(Queue, &LocalCqe);
                    Unflushed = 0;
                }
                else if (Unflushed >= FSP_RING_USER_CQ_BATCH_FLUSH && (i + 1U) < avail)
                {
                    /* 批次过长时中途冲刷一次 CQ 释放槽位与降低尾延迟，不进入睡眠 */
                    FspRingPublishCursors(Queue);
                    NTSTATUS MidSt = FspRingFastDoorbellCall(
                        Client->VolumeHandle,
                        Queue->QueueId,
                        FSP_RING_DOORBELL_FLAG_DRAIN_CQ);
                    Unflushed = 0;
                    if (!NT_SUCCESS(MidSt))
                        goto exit_loop;
                }
            }

            /* 一次性发布本批 SqHead + CqTail（消除逐条 SQE 的跨核 Cache Line 乒乓） */
            FspRingPublishCursors(Queue);

            /* 若停机中或故障态，仅冲刷 CQE 不等待 */
            BOOLEAN Stopping =
                (0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0)) ||
                (FSP_RING_STATE_ACTIVE != ReadAcquire(&Queue->Header->KernelState));

            UINT32 DoorbellFlags = FSP_RING_DOORBELL_FLAG_DRAIN_CQ;
            if (!Stopping)
                DoorbellFlags |= FSP_RING_DOORBELL_FLAG_WAIT_SQ;

            /* 单次 FastIo 合并：同步内联完成本批所有客户端 IRP + 复检新 SQE + 仅真正为空时睡眠 */
            NTSTATUS St = FspRingFastDoorbellCall(
                Client->VolumeHandle,
                Queue->QueueId,
                DoorbellFlags);
            if (!NT_SUCCESS(St))
                goto exit_loop;

            continue;
        }

        if (0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0) ||
            FSP_RING_STATE_ACTIVE != ReadAcquire(&Queue->Header->KernelState))
        {
            /* 退出前做最后一次已交付 SQE 检查，避免 BEGIN_DRAIN 与最后一条 SQE 竞争 */
            if (Queue->LocalSqHead != (UINT32)ReadAcquire(&Queue->Header->SqTail) &&
                FSP_RING_STATE_FAULTED != ReadAcquire(&Queue->Header->KernelState))
                continue;
            break;
        }

        /* 空闲态：直接经 FastIo WAIT_SQ 阻塞等待新 SQE（零自旋、零多余事件系统调用） */
        NTSTATUS WaitSt = FspRingFastDoorbellCall(
            Client->VolumeHandle,
            Queue->QueueId,
            FSP_RING_DOORBELL_FLAG_WAIT_SQ);
        if (!NT_SUCCESS(WaitSt))
            break;
    }

exit_loop:
    InterlockedExchange(&Queue->Header->UserState, FSP_RING_USER_STOPPING);
    FspRingPublishCursors(Queue);
    (VOID)FspRingFastDoorbellCall(
        Client->VolumeHandle,
        Queue->QueueId,
        FSP_RING_DOORBELL_FLAG_DRAIN_CQ);
    return 0;
}

/* ==================== 公开 DLL API ==================== */

FSP_API NTSTATUS FspRingQueryCaps(HANDLE VolumeHandle, FSP_RING_CAPS *Caps)
{
    if (0 == Caps || INVALID_HANDLE_VALUE == VolumeHandle || 0 == VolumeHandle)
        return STATUS_INVALID_PARAMETER;

    DWORD Bytes = 0;
    return FspRingDeviceIoControlSync(
        VolumeHandle,
        FSP_IOCTL_RING_QUERY_CAPS,
        0, 0,
        Caps, sizeof(*Caps),
        &Bytes);
}

FSP_API NTSTATUS FspRingClientCreate(
    FSP_FILE_SYSTEM *FileSystem,
    const FSP_RING_CLIENT_CONFIG *Config,
    FSP_RING_CLIENT **PClient)
{
    if (0 == FileSystem || 0 == PClient)
        return STATUS_INVALID_PARAMETER;
    *PClient = 0;

    UINT32 QueueCount = (0 != Config && 0 != Config->QueueCount) ?
        Config->QueueCount : FSP_RING_DEFAULT_QUEUES;
    if (QueueCount < FSP_RING_MIN_QUEUES || QueueCount > FSP_RING_MAX_QUEUES)
        return STATUS_INVALID_PARAMETER;

    FSP_RING_CLIENT *Client = (FSP_RING_CLIENT *)MemAlloc(sizeof(*Client));
    if (0 == Client)
        return STATUS_INSUFFICIENT_RESOURCES;
    memset(Client, 0, sizeof(*Client));

    Client->FileSystem = FileSystem;
    Client->VolumeHandle = FileSystem->VolumeHandle;
    Client->QueueCount = QueueCount;

    Client->QueuesRaw = MemAlloc(sizeof(FSP_RING_USER_QUEUE) * QueueCount + FSP_RING_CACHELINE_SIZE);
    if (0 == Client->QueuesRaw)
    {
        FspRingClientDelete(Client);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Client->Queues = (FSP_RING_USER_QUEUE *)(((UINT_PTR)Client->QueuesRaw + (FSP_RING_CACHELINE_SIZE - 1U)) &
                                             ~(UINT_PTR)(FSP_RING_CACHELINE_SIZE - 1U));
    memset(Client->Queues, 0, sizeof(FSP_RING_USER_QUEUE) * QueueCount);

    FSP_RING_ATTACH_IN In;
    FSP_RING_ATTACH_OUT Out;
    memset(&In, 0, sizeof(In));
    memset(&Out, 0, sizeof(Out));

    for (UINT32 q = 0; q < QueueCount; q++)
    {
        Client->Queues[q].Client = Client;
        Client->Queues[q].QueueId = q;
        Client->Queues[q].UserWakeEvent = CreateEventW(0, FALSE, FALSE, 0);
        if (0 == Client->Queues[q].UserWakeEvent)
        {
            NTSTATUS Err = FspNtStatusFromWin32(GetLastError());
            FspRingClientDelete(Client);
            return Err;
        }
        In.UserWakeEventHandles[q] = (UINT64)(UINT_PTR)Client->Queues[q].UserWakeEvent;
    }

    In.Version = FSP_RING_PROTOCOL_VERSION;
    In.Flags = 0;
    In.QueueCount = QueueCount;
    In.SqDepth = (0 != Config) ? Config->SqDepth : 0;
    In.CqDepth = (0 != Config) ? Config->CqDepth : 0;
    In.SmallSlotCount = (0 != Config) ? Config->SmallSlotCount : 0;
    In.LargeSlotCount = (0 != Config) ? Config->LargeSlotCount : 0;

    if (0 != Config)
        Client->FaultInjectBadCqe = (LONG)Config->FaultInjectBadCqe;

    DWORD Bytes = 0;
    NTSTATUS Status = FspRingDeviceIoControlSync(
        Client->VolumeHandle,
        FSP_IOCTL_RING_ATTACH,
        &In, sizeof(In),
        &Out, sizeof(Out),
        &Bytes);
    if (!NT_SUCCESS(Status))
    {
        FspRingClientDelete(Client);
        return Status;
    }

    if (Bytes < sizeof(Out) || 0 == Out.UserMappingAddress ||
        Out.SectionSize < FSP_RING_PAGE_SIZE || Out.QueueCount != QueueCount ||
        0 == Out.QueueStride)
    {
        FSP_RING_DETACH_OUT DetachOut;
        (VOID)FspRingDeviceIoControlSync(
            Client->VolumeHandle, FSP_IOCTL_RING_DETACH,
            0, 0, &DetachOut, sizeof(DetachOut), 0);
        FspRingClientDelete(Client);
        return STATUS_INTERNAL_ERROR;
    }

    Client->Attached = TRUE;
    Client->UserMapping = (UINT8 *)(UINT_PTR)Out.UserMappingAddress;
    Client->SectionSize = (SIZE_T)Out.SectionSize;
    Client->QueueStride = Out.QueueStride;
    Client->Epoch = Out.Epoch;
    Client->SqCapacity = Out.SqCapacity;
    Client->SqMask = Out.SqCapacity - 1U;
    Client->CqCapacity = Out.CqCapacity;
    Client->CqMask = Out.CqCapacity - 1U;
    Client->SharedStats = (const FSP_RING_STATS *)(Client->UserMapping + Out.StatsOffset);

    for (UINT32 q = 0; q < QueueCount; q++)
    {
        FSP_RING_USER_QUEUE *Q = &Client->Queues[q];
        UINT64 BaseOff = (UINT64)q * Out.QueueStride;
        UINT8 *BasePtr = Client->UserMapping + BaseOff;

        Q->QueueBaseOffset = BaseOff;
        Q->QueueEndOffset = BaseOff + Out.QueueStride;
        Q->Header = (FSP_RING_QUEUE_HEADER *)(BasePtr + Out.HeaderOffset);
        Q->SqEntries = (const FSP_RING_SQE *)(BasePtr + Out.SqOffset);
        Q->CqEntries = (FSP_RING_CQE *)(BasePtr + Out.CqOffset);
    }

    *PClient = Client;
    return STATUS_SUCCESS;
}

FSP_API NTSTATUS FspRingClientStart(FSP_RING_CLIENT *Client)
{
    if (0 == Client || !Client->Attached || 0 == Client->Queues)
        return STATUS_INVALID_PARAMETER;

    for (UINT32 q = 0; q < Client->QueueCount; q++)
    {
        if (0 != Client->Queues[q].PumpThread)
            return STATUS_INVALID_PARAMETER;
    }

    /* 在 Start 时一次性采样 OperationGuard 策略，热路径零重复分支判断 */
    Client->NeedGuard =
        (FSP_FILE_SYSTEM_OPERATION_GUARD_STRATEGY_FINE != Client->FileSystem->OpGuardStrategy) ||
        (FspFileSystemOpEnter != Client->FileSystem->EnterOperation);

    for (UINT32 q = 0; q < Client->QueueCount; q++)
    {
        Client->Queues[q].PumpThread = CreateThread(
            0, 0, FspRingUserPumpThread, &Client->Queues[q], 0, 0);
        if (0 == Client->Queues[q].PumpThread)
        {
            NTSTATUS Err = FspNtStatusFromWin32(GetLastError());
            (VOID)FspRingClientStop(Client, 0);
            return Err;
        }
    }

    return STATUS_SUCCESS;
}

FSP_API NTSTATUS FspRingClientStop(FSP_RING_CLIENT *Client, FSP_RING_STATS *FinalStats)
{
    if (0 == Client)
        return STATUS_INVALID_PARAMETER;

    if (0 != FinalStats)
        memset(FinalStats, 0, sizeof(*FinalStats));

    if (Client->Attached)
    {
        /* 两阶段优雅停机（RINGPOC-04）：
         * 阶段 1：通知内核置 DRAINING、同步全队列 SqLock 停新发布并唤醒全部 WAIT_SQ 用户泵，不解映射。 */
        FSP_RING_DOORBELL_IN DrainIn;
        DrainIn.Flags = FSP_RING_DOORBELL_FLAG_BEGIN_DRAIN | FSP_RING_DOORBELL_FLAG_ALL_QUEUES;
        DrainIn.QueueId = FSP_RING_QUEUE_ALL;
        DrainIn.TimeoutMs = 0;
        DrainIn.Reserved0 = 0;
        (VOID)FspRingDeviceIoControlSync(
            Client->VolumeHandle,
            FSP_IOCTL_RING_DOORBELL,
            &DrainIn, sizeof(DrainIn),
            0, 0, 0);

        InterlockedExchange(&Client->StopRequested, 1);
        if (0 != Client->Queues)
        {
            for (UINT32 q = 0; q < Client->QueueCount; q++)
            {
                if (0 != Client->Queues[q].UserWakeEvent)
                    SetEvent(Client->Queues[q].UserWakeEvent);
            }
        }
    }

    if (0 != Client->Queues)
    {
        for (UINT32 q = 0; q < Client->QueueCount; q++)
        {
            if (0 != Client->Queues[q].PumpThread)
            {
                WaitForSingleObject(Client->Queues[q].PumpThread, INFINITE);
                CloseHandle(Client->Queues[q].PumpThread);
                Client->Queues[q].PumpThread = 0;
            }
        }
    }

    /* 阶段 2：所有用户泵已彻底退出不再访问共享视图，安全执行 DETACH */
    NTSTATUS Status = STATUS_SUCCESS;
    if (Client->Attached)
    {
        FSP_RING_DETACH_OUT DetachOut;
        DWORD Bytes = 0;
        memset(&DetachOut, 0, sizeof(DetachOut));
        Status = FspRingDeviceIoControlSync(
            Client->VolumeHandle,
            FSP_IOCTL_RING_DETACH,
            0, 0,
            &DetachOut, sizeof(DetachOut),
            &Bytes);
        Client->Attached = FALSE;
        Client->UserMapping = 0;
        Client->SharedStats = 0;
        if (0 != Client->Queues)
        {
            for (UINT32 q = 0; q < Client->QueueCount; q++)
            {
                Client->Queues[q].Header = 0;
                Client->Queues[q].SqEntries = 0;
                Client->Queues[q].CqEntries = 0;
            }
        }

        if (0 != FinalStats && NT_SUCCESS(Status) && Bytes >= sizeof(DetachOut))
            memcpy(FinalStats, &DetachOut.Stats, sizeof(*FinalStats));
    }

    return Status;
}

FSP_API VOID FspRingClientDelete(FSP_RING_CLIENT *Client)
{
    if (0 == Client)
        return;

    BOOLEAN HasPump = FALSE;
    if (0 != Client->Queues)
    {
        for (UINT32 q = 0; q < Client->QueueCount; q++)
        {
            if (0 != Client->Queues[q].PumpThread)
                HasPump = TRUE;
        }
    }

    if (Client->Attached || HasPump)
        (VOID)FspRingClientStop(Client, 0);

    if (0 != Client->Queues)
    {
        for (UINT32 q = 0; q < Client->QueueCount; q++)
        {
            if (0 != Client->Queues[q].UserWakeEvent)
                CloseHandle(Client->Queues[q].UserWakeEvent);
        }
        MemFree(Client->QueuesRaw);
        Client->QueuesRaw = 0;
        Client->Queues = 0;
    }

    MemFree(Client);
}

FSP_API NTSTATUS FspRingClientGetStats(FSP_RING_CLIENT *Client, FSP_RING_STATS *Stats)
{
    if (0 == Client || 0 == Stats || !Client->Attached)
        return STATUS_INVALID_PARAMETER;

    FSP_RING_DOORBELL_IN In;
    FSP_RING_DOORBELL_OUT Out;
    DWORD Bytes = 0;
    In.Flags = FSP_RING_DOORBELL_FLAG_ALL_QUEUES;
    In.QueueId = FSP_RING_QUEUE_ALL;
    In.TimeoutMs = 0;
    In.Reserved0 = 0;
    memset(&Out, 0, sizeof(Out));

    NTSTATUS Status = FspRingDeviceIoControlSync(
        Client->VolumeHandle,
        FSP_IOCTL_RING_DOORBELL,
        &In, sizeof(In),
        &Out, sizeof(Out),
        &Bytes);
    if (NT_SUCCESS(Status) && Bytes >= sizeof(Out))
        memcpy(Stats, &Out.Stats, sizeof(*Stats));
    return Status;
}
