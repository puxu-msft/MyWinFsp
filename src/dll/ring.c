/**
 * @file dll/ring.c
 *
 * [长期有效] FSP-Ring v1 用户态轻量 SPSC 客户端与统计/故障注入辅助。
 * 遵循 WinFsp DLL 零 CRT 规范（仅用 MemAlloc/MemFree/Win32 API，单函数栈 < 4 KiB）。
 */

#include <dll/library.h>

#define FSP_RING_USER_SHORT_SPIN_ITERS  48U
#define FSP_RING_USER_CQ_BATCH_FLUSH    16U

struct _FSP_RING_CLIENT
{
    FSP_FILE_SYSTEM *FileSystem;
    HANDLE VolumeHandle;
    HANDLE UserWakeEvent;
    HANDLE KernelDoorbellEvent;
    HANDLE StopEvent;
    HANDLE PumpThread;

    UINT8 *UserMapping;
    SIZE_T SectionSize;
    UINT32 Epoch;
    UINT32 SqCapacity;
    UINT32 SqMask;
    UINT32 CqCapacity;
    UINT32 CqMask;

    FSP_RING_QUEUE_HEADER *Header;
    const FSP_RING_STATS *SharedStats;
    const FSP_RING_SQE *SqEntries;
    FSP_RING_CQE *CqEntries;

    UINT32 LocalSqHead;
    UINT32 LocalCqTail;

    volatile LONG StopRequested;
    volatile LONG FaultInjectBadCqe;
    volatile LONG FaultInjectedDone;
    BOOLEAN Attached;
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

static inline VOID FspRingWakeKernelIfNeeded(FSP_RING_CLIENT *Client, BOOLEAN Force)
{
    MemoryBarrier();
    if (Force || 0 != ReadAcquire(&Client->Header->KernelNeedsWakeup))
    {
        if (Force || 0 != InterlockedExchange(&Client->Header->KernelNeedsWakeup, 0))
            SetEvent(Client->KernelDoorbellEvent);
    }
}

static BOOLEAN FspRingWaitCqSpace(FSP_RING_CLIENT *Client, UINT32 Needed)
{
    UINT32 Spins = 0;
    for (;;)
    {
        UINT32 cqHead = (UINT32)ReadAcquire(&Client->Header->CqHead);
        UINT32 used = (UINT32)(Client->LocalCqTail - cqHead);
        if (used <= Client->CqCapacity && (Client->CqCapacity - used) >= Needed)
            return TRUE;

        if (0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0) ||
            FSP_RING_STATE_FAULTED == ReadAcquire(&Client->Header->KernelState) ||
            FSP_RING_STATE_DETACHED == ReadAcquire(&Client->Header->KernelState))
            return FALSE;

        /* 确保内核被唤醒以收割 CQ */
        FspRingWakeKernelIfNeeded(Client, Spins > 32);
        if (Spins < 64)
        {
            YieldProcessor();
            Spins++;
        }
        else
        {
            SwitchToThread();
        }
    }
}

static VOID FspRingPushCqe(FSP_RING_CLIENT *Client, const FSP_RING_CQE *Cqe)
{
    UINT32 idx = Client->LocalCqTail & Client->CqMask;
    memcpy(&Client->CqEntries[idx], Cqe, sizeof(*Cqe));
    Client->LocalCqTail++;
}

static VOID FspRingFlushCq(FSP_RING_CLIENT *Client, BOOLEAN ForceWake)
{
    WriteRelease(&Client->Header->CqTail, (LONG)Client->LocalCqTail);
    FspRingWakeKernelIfNeeded(Client, ForceWake);
}

static VOID FspRingInjectBadCqesOnce(FSP_RING_CLIENT *Client, const FSP_RING_CQE *ValidCqe)
{
    if (0 == InterlockedCompareExchange(&Client->FaultInjectBadCqe, 0, 0))
        return;
    if (0 != InterlockedCompareExchange(&Client->FaultInjectedDone, 1, 0))
        return;

    /* 立即先刷出正常 CQE 并等待内核完成它，再注入 5 条坏 CQE 精确验证内核丢弃逻辑 */
    FspRingFlushCq(Client, TRUE);
    for (UINT32 w = 0; w < 200; w++)
    {
        if ((UINT32)ReadAcquire(&Client->Header->CqHead) == Client->LocalCqTail)
            break;
        Sleep(1);
    }

    if (!FspRingWaitCqSpace(Client, 5))
        return;

    UINT32 origEpoch = FspRingRequestIdEpoch(ValidCqe->RequestId);
    UINT32 origGen = FspRingRequestIdGeneration(ValidCqe->RequestId);
    UINT32 origSlot = FspRingRequestIdSlot(ValidCqe->RequestId);

    FSP_RING_CQE Bad;

    /* 1. 越界 SlotIndex -> InvalidCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.RequestId = FspRingMakeRequestId(origEpoch, origGen, 0x00FFFFFEU);
    FspRingPushCqe(Client, &Bad);

    /* 2. 错 Epoch -> InvalidCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.RequestId = FspRingMakeRequestId((origEpoch ^ 0x5555U) | 1U, origGen, origSlot);
    FspRingPushCqe(Client, &Bad);

    /* 3. 非零保留位 -> InvalidCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.Reserved0 = 0xDEADBEEFU;
    FspRingPushCqe(Client, &Bad);

    /* 4. 错 Generation -> StaleCqeDropped++ */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    Bad.RequestId = FspRingMakeRequestId(origEpoch, ((origGen ^ 0x1234U) | 1U), origSlot);
    FspRingPushCqe(Client, &Bad);

    /* 5. 重复已完成的 RequestId -> StaleCqeDropped++（绝不重复完成 IRP） */
    memcpy(&Bad, ValidCqe, sizeof(Bad));
    FspRingPushCqe(Client, &Bad);

    FspRingFlushCq(Client, TRUE);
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

static VOID FspRingExecuteSqe(
    FSP_RING_CLIENT *Client,
    const FSP_RING_SQE *Sqe,
    FSP_RING_CQE *OutCqe)
{
    FSP_FILE_SYSTEM *FileSystem = Client->FileSystem;
    FSP_FSCTL_TRANSACT_FULL_CONTEXT FullCtx;
    FullCtx.UserContext = Sqe->UserContext;
    FullCtx.UserContext2 = Sqe->UserContext2;
    PVOID FileContext = FspRingResolveFileContext(FileSystem, &FullCtx);

    memset(OutCqe, 0, sizeof(*OutCqe));
    OutCqe->RequestId = Sqe->RequestId;
    OutCqe->Kind = Sqe->Kind;

    BOOLEAN NeedGuard =
        (FSP_FILE_SYSTEM_OPERATION_GUARD_STRATEGY_FINE != FileSystem->OpGuardStrategy) ||
        (FspFileSystemOpEnter != FileSystem->EnterOperation);

    UINT8 GuardReqBytes[sizeof(FSP_FSCTL_TRANSACT_REQ)];
    UINT8 GuardRspBytes[sizeof(FSP_FSCTL_TRANSACT_RSP)];
    FSP_FSCTL_TRANSACT_REQ *GuardReq = (FSP_FSCTL_TRANSACT_REQ *)GuardReqBytes;
    FSP_FSCTL_TRANSACT_RSP *GuardRsp = (FSP_FSCTL_TRANSACT_RSP *)GuardRspBytes;
    if (NeedGuard)
    {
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
    }

    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG BytesTransferred = 0;

    if (FspFsctlTransactReadKind == Sqe->Kind)
    {
        UINT32 Len = Sqe->Op.Read.Length;
        UINT64 Off = Sqe->Op.Read.DataOffset;
        if (0 == FileSystem->Interface->Read)
            Status = STATUS_INVALID_DEVICE_REQUEST;
        else if (0 < Len && (Off > Client->SectionSize || Len > Client->SectionSize - Off))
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
                if (BytesTransferred > Len)
                    BytesTransferred = Len;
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
        else if (0 < Len && (Off > Client->SectionSize || Len > Client->SectionSize - Off))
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
                if (BytesTransferred > Len)
                    BytesTransferred = Len;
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

    if (NeedGuard)
        FspFileSystemLeaveOperation(FileSystem, GuardReq, GuardRsp);

    OutCqe->IoStatus.Status = (UINT32)Status;
}

static DWORD WINAPI FspRingUserPumpThread(PVOID Param)
{
    FSP_RING_CLIENT *Client = (FSP_RING_CLIENT *)Param;
    HANDLE WaitHandles[2];
    WaitHandles[0] = Client->UserWakeEvent;
    WaitHandles[1] = Client->StopEvent;

    InterlockedExchange(&Client->Header->UserState, FSP_RING_USER_RUNNING);

    for (;;)
    {
        UINT32 sqTail = (UINT32)ReadAcquire(&Client->Header->SqTail);
        UINT32 avail = (UINT32)(sqTail - Client->LocalSqHead);
        if (avail > Client->SqCapacity)
            avail = Client->SqCapacity;

        if (0 < avail)
        {
            UINT32 Unflushed = 0;
            for (UINT32 i = 0; i < avail; i++)
            {
                FSP_RING_SQE LocalSqe;
                FSP_RING_CQE LocalCqe;
                UINT32 sqIdx = Client->LocalSqHead & Client->SqMask;

                memcpy(&LocalSqe, &Client->SqEntries[sqIdx], sizeof(LocalSqe));
                Client->LocalSqHead++;
                WriteRelease(&Client->Header->SqHead, (LONG)Client->LocalSqHead);

                FspRingExecuteSqe(Client, &LocalSqe, &LocalCqe);

                if (!FspRingWaitCqSpace(Client, 1))
                    goto exit_loop;

                FspRingPushCqe(Client, &LocalCqe);
                Unflushed++;

                if (0 != Client->FaultInjectBadCqe && 0 == Client->FaultInjectedDone)
                {
                    FspRingInjectBadCqesOnce(Client, &LocalCqe);
                    Unflushed = 0;
                }
                else if (Unflushed >= FSP_RING_USER_CQ_BATCH_FLUSH)
                {
                    FspRingFlushCq(Client, FALSE);
                    Unflushed = 0;
                }
            }

            if (0 < Unflushed)
                FspRingFlushCq(Client, FALSE);

            /* 刚处理完有效流量时执行极短跨核传播微自旋，零轻载空转代价 */
            BOOLEAN More = FALSE;
            for (UINT32 spin = 0; spin < FSP_RING_USER_SHORT_SPIN_ITERS; spin++)
            {
                if (Client->LocalSqHead != (UINT32)ReadAcquire(&Client->Header->SqTail) ||
                    0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0))
                {
                    More = TRUE;
                    break;
                }
                YieldProcessor();
            }
            if (More)
                continue;
        }

        if (0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0) ||
            FSP_RING_STATE_ACTIVE != ReadAcquire(&Client->Header->KernelState))
        {
            /* 退出前做最后一次已交付 SQE 检查，避免 DRAINING 与最后一条 SQE 竞争 */
            if (Client->LocalSqHead != (UINT32)ReadAcquire(&Client->Header->SqTail) &&
                FSP_RING_STATE_FAULTED != ReadAcquire(&Client->Header->KernelState))
                continue;
            break;
        }

        /* 严格双边屏障睡眠协议（RING-04）：置标志 -> MemoryBarrier -> 复查谓词 -> Wait */
        InterlockedExchange(&Client->Header->UserNeedsWakeup, 1);
        MemoryBarrier();

        if (Client->LocalSqHead != (UINT32)ReadAcquire(&Client->Header->SqTail) ||
            0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0) ||
            FSP_RING_STATE_ACTIVE != ReadAcquire(&Client->Header->KernelState))
        {
            InterlockedExchange(&Client->Header->UserNeedsWakeup, 0);
            continue;
        }

        WaitForMultipleObjects(2, WaitHandles, FALSE, INFINITE);
        InterlockedExchange(&Client->Header->UserNeedsWakeup, 0);
    }

exit_loop:
    InterlockedExchange(&Client->Header->UserState, FSP_RING_USER_STOPPING);
    FspRingFlushCq(Client, TRUE);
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

    FSP_RING_CLIENT *Client = (FSP_RING_CLIENT *)MemAlloc(sizeof(*Client));
    if (0 == Client)
        return STATUS_INSUFFICIENT_RESOURCES;
    memset(Client, 0, sizeof(*Client));

    Client->FileSystem = FileSystem;
    Client->VolumeHandle = FileSystem->VolumeHandle;

    Client->UserWakeEvent = CreateEventW(0, FALSE, FALSE, 0);
    Client->KernelDoorbellEvent = CreateEventW(0, FALSE, FALSE, 0);
    Client->StopEvent = CreateEventW(0, TRUE, FALSE, 0);
    if (0 == Client->UserWakeEvent || 0 == Client->KernelDoorbellEvent || 0 == Client->StopEvent)
    {
        NTSTATUS Err = FspNtStatusFromWin32(GetLastError());
        FspRingClientDelete(Client);
        return Err;
    }

    FSP_RING_ATTACH_IN In;
    FSP_RING_ATTACH_OUT Out;
    memset(&In, 0, sizeof(In));
    memset(&Out, 0, sizeof(Out));

    In.Version = FSP_RING_PROTOCOL_VERSION;
    In.Flags = 0;
    In.SqDepth = (0 != Config) ? Config->SqDepth : 0;
    In.CqDepth = (0 != Config) ? Config->CqDepth : 0;
    In.SmallSlotCount = (0 != Config) ? Config->SmallSlotCount : 0;
    In.LargeSlotCount = (0 != Config) ? Config->LargeSlotCount : 0;
    In.UserWakeEventHandle = (UINT64)(UINT_PTR)Client->UserWakeEvent;
    In.KernelDoorbellEventHandle = (UINT64)(UINT_PTR)Client->KernelDoorbellEvent;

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
        Out.SectionSize < FSP_RING_PAGE_SIZE)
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
    Client->Epoch = Out.Epoch;
    Client->SqCapacity = Out.SqCapacity;
    Client->SqMask = Out.SqCapacity - 1U;
    Client->CqCapacity = Out.CqCapacity;
    Client->CqMask = Out.CqCapacity - 1U;
    Client->Header = (FSP_RING_QUEUE_HEADER *)(Client->UserMapping + Out.HeaderOffset);
    Client->SharedStats = (const FSP_RING_STATS *)(Client->UserMapping + Out.StatsOffset);
    Client->SqEntries = (const FSP_RING_SQE *)(Client->UserMapping + Out.SqOffset);
    Client->CqEntries = (FSP_RING_CQE *)(Client->UserMapping + Out.CqOffset);

    *PClient = Client;
    return STATUS_SUCCESS;
}

FSP_API NTSTATUS FspRingClientStart(FSP_RING_CLIENT *Client)
{
    if (0 == Client || !Client->Attached || 0 != Client->PumpThread)
        return STATUS_INVALID_PARAMETER;

    Client->PumpThread = CreateThread(0, 0, FspRingUserPumpThread, Client, 0, 0);
    if (0 == Client->PumpThread)
        return FspNtStatusFromWin32(GetLastError());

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
         * 阶段 1：先通知内核置 DRAINING、停新发布并唤醒用户泵，但不解除共享内存映射；
         *         等待用户泵处理完所有已交付 SQE、刷出所有 CQE 并彻底退出后再调 DETACH。 */
        FSP_RING_DOORBELL_IN DrainIn;
        DrainIn.Flags = FSP_RING_DOORBELL_FLAG_BEGIN_DRAIN | FSP_RING_DOORBELL_FLAG_WAKE;
        DrainIn.Reserved0 = 0;
        (VOID)FspRingDeviceIoControlSync(
            Client->VolumeHandle,
            FSP_IOCTL_RING_DOORBELL,
            &DrainIn, sizeof(DrainIn),
            0, 0, 0);

        InterlockedExchange(&Client->StopRequested, 1);
        SetEvent(Client->StopEvent);
        SetEvent(Client->UserWakeEvent);
    }

    if (0 != Client->PumpThread)
    {
        WaitForSingleObject(Client->PumpThread, INFINITE);
        CloseHandle(Client->PumpThread);
        Client->PumpThread = 0;
    }

    /* 阶段 2：用户泵已彻底退出不再访问共享视图，安全执行 DETACH（冲刷 CQE、停内核泵并解绑映射） */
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
        Client->Header = 0;
        Client->SharedStats = 0;
        Client->SqEntries = 0;
        Client->CqEntries = 0;

        if (0 != FinalStats && NT_SUCCESS(Status) && Bytes >= sizeof(DetachOut))
            memcpy(FinalStats, &DetachOut.Stats, sizeof(*FinalStats));
    }

    return Status;
}

FSP_API VOID FspRingClientDelete(FSP_RING_CLIENT *Client)
{
    if (0 == Client)
        return;

    if (Client->Attached || 0 != Client->PumpThread)
        (VOID)FspRingClientStop(Client, 0);

    if (0 != Client->StopEvent)
        CloseHandle(Client->StopEvent);
    if (0 != Client->KernelDoorbellEvent)
        CloseHandle(Client->KernelDoorbellEvent);
    if (0 != Client->UserWakeEvent)
        CloseHandle(Client->UserWakeEvent);

    MemFree(Client);
}

FSP_API NTSTATUS FspRingClientGetStats(FSP_RING_CLIENT *Client, FSP_RING_STATS *Stats)
{
    if (0 == Client || 0 == Stats || !Client->Attached)
        return STATUS_INVALID_PARAMETER;

    FSP_RING_DOORBELL_IN In;
    FSP_RING_DOORBELL_OUT Out;
    DWORD Bytes = 0;
    In.Flags = 0;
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
