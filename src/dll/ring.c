/**
 * @file dll/ring.c
 *
 * [长期有效] FSP-Ring v2 (0x00020000) 用户态客户端：
 *   - 共享 SQ 批量拉取 + 每工作线程独立 CQ/Slot/AuxArena + LIFO 热工作线程唤醒；
 *   - 完整支持 6 类操作（Read / Write / QueryInformation / FlushBuffers / SetInformation / QueryDirectory）；
 *   - 支持真异步乱序跨队列完成（AsyncHandler + FspRingCompleteAsync / FspRingSubmitCqesAsync）；
 *   - 暴露 FspRingGetCurrentSqeInfo、FspFileSystemInvalidateFileCache 与 FspFileSystemGetVolDiagSnapshot。
 * 遵循 WinFsp DLL 零 CRT 规范（仅用 MemAlloc/MemFree/Win32 API，单函数栈 < 4 KiB）。
 */

#include <dll/library.h>

#define FSP_RING_USER_CQ_BATCH_FLUSH    32U

/* 线程局部当前 SQE 语义指针（零 CRT，基于 InitOnce + TlsAlloc） */
static INIT_ONCE g_FspRingSqeTlsOnce = INIT_ONCE_STATIC_INIT;
static DWORD g_FspRingSqeTlsIndex = TLS_OUT_OF_INDEXES;

static BOOL CALLBACK FspRingInitSqeTls(PINIT_ONCE InitOnce, PVOID Parameter, PVOID *Context)
{
    (VOID)InitOnce;
    (VOID)Parameter;
    (VOID)Context;
    InterlockedExchange((volatile LONG *)&g_FspRingSqeTlsIndex, (LONG)TlsAlloc());
    return TRUE;
}

static inline DWORD FspRingGetSqeTlsIndex(VOID)
{
    InitOnceExecuteOnce(&g_FspRingSqeTlsOnce, FspRingInitSqeTls, 0, 0);
    return (DWORD)ReadAcquire((volatile LONG *)&g_FspRingSqeTlsIndex);
}

VOID FspRingFinalize(BOOLEAN Dynamic)
{
    if (Dynamic)
    {
        DWORD TlsIdx = (DWORD)InterlockedExchange(
            (volatile LONG *)&g_FspRingSqeTlsIndex,
            (LONG)TLS_OUT_OF_INDEXES);
        if (TLS_OUT_OF_INDEXES != TlsIdx)
            TlsFree(TlsIdx);
    }
}

typedef __declspec(align(64)) struct _FSP_RING_USER_QUEUE
{
    struct _FSP_RING_CLIENT *Client;
    UINT32 QueueId;
    UINT32 Pad0;

    HANDLE PumpThread;
    SRWLOCK CqWriteLock;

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
    BOOLEAN AsyncMode;

    FSP_RING_ASYNC_HANDLER AsyncHandler;
    PVOID AsyncHandlerContext;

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

static inline VOID FspRingPublishSqHead(FSP_RING_USER_QUEUE *Queue)
{
    WriteRelease(&Queue->Header->SqHead, (LONG)Queue->LocalSqHead);
}

static inline VOID FspRingPublishCqTail(FSP_RING_USER_QUEUE *Queue)
{
    WriteRelease(&Queue->Header->CqTail, (LONG)Queue->LocalCqTail);
}

static inline VOID FspRingPublishCursors(FSP_RING_USER_QUEUE *Queue)
{
    WriteRelease(&Queue->Header->SqHead, (LONG)Queue->LocalSqHead);
    WriteRelease(&Queue->Header->CqTail, (LONG)Queue->LocalCqTail);
}

/* 必须在未持有或仅由单线程调用时确保 CQ 空间（异步模式由调用方在 CqWriteLock 下调用，需要冲刷时释放锁后再重检） */
static BOOLEAN FspRingEnsureCqSpaceLocked(FSP_RING_USER_QUEUE *Queue, UINT32 Needed, BOOLEAN LockHeld)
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

        FspRingPublishCqTail(Queue);
        if (LockHeld)
            ReleaseSRWLockExclusive(&Queue->CqWriteLock);

        NTSTATUS St = FspRingFastDoorbellCall(
            Client->VolumeHandle,
            Queue->QueueId,
            FSP_RING_DOORBELL_FLAG_DRAIN_CQ);

        if (LockHeld)
            AcquireSRWLockExclusive(&Queue->CqWriteLock);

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

    AcquireSRWLockExclusive(&Queue->CqWriteLock);
    FspRingPublishCursors(Queue);
    ReleaseSRWLockExclusive(&Queue->CqWriteLock);
    (VOID)FspRingFastDoorbellCall(Client->VolumeHandle, Queue->QueueId, FSP_RING_DOORBELL_FLAG_DRAIN_CQ);

    AcquireSRWLockExclusive(&Queue->CqWriteLock);
    if (!FspRingEnsureCqSpaceLocked(Queue, 5, TRUE))
    {
        ReleaseSRWLockExclusive(&Queue->CqWriteLock);
        return;
    }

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
    ReleaseSRWLockExclusive(&Queue->CqWriteLock);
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

static NTSTATUS FspRingQueryDirByName(
    FSP_FILE_SYSTEM *FileSystem,
    PVOID FileContext,
    PWSTR FileName,
    PVOID Buffer,
    ULONG Length,
    PULONG PBytesTransferred)
{
    union
    {
        FSP_FSCTL_DIR_INFO V;
        UINT8 B[sizeof(FSP_FSCTL_DIR_INFO) + 255 * sizeof(WCHAR)];
    } DirInfoBuf;
    FSP_FSCTL_DIR_INFO *DirInfo = &DirInfoBuf.V;

    memset(DirInfo, 0, sizeof(*DirInfo));
    NTSTATUS Result = FileSystem->Interface->GetDirInfoByName(FileSystem, FileContext, FileName, DirInfo);
    if (NT_SUCCESS(Result))
    {
        if (FspFileSystemAddDirInfo(DirInfo, Buffer, Length, PBytesTransferred))
            FspFileSystemAddDirInfo(0, Buffer, Length, PBytesTransferred);
    }
    else if (STATUS_OBJECT_NAME_NOT_FOUND == Result)
    {
        Result = STATUS_SUCCESS;
        FspFileSystemAddDirInfo(0, Buffer, Length, PBytesTransferred);
    }
    return Result;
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
    else if (FspFsctlTransactFlushBuffersKind == Sqe->Kind)
    {
        if (0 == FileSystem->Interface->Flush)
            Status = STATUS_INVALID_DEVICE_REQUEST;
        else
        {
            PVOID FlushCtx = (0 == Sqe->UserContext && 0 == Sqe->UserContext2) ? 0 : FileContext;
            Status = FileSystem->Interface->Flush(
                FileSystem,
                FlushCtx,
                &OutCqe->Op.FlushBuffers.FileInfo);
            if (NT_SUCCESS(Status) && 0 != FlushCtx)
                OutCqe->Flags |= FSP_RING_CQE_FLAG_HAS_FILE_INFO;
        }
    }
    else if (FspFsctlTransactSetInformationKind == Sqe->Kind)
    {
        switch (Sqe->Op.SetInformation.FileInformationClass)
        {
        case 4/*FileBasicInformation*/:
            if (0 != FileSystem->Interface->SetBasicInfo)
            {
                Status = FileSystem->Interface->SetBasicInfo(
                    FileSystem,
                    FileContext,
                    Sqe->Op.SetInformation.FileAttributes,
                    Sqe->Op.SetInformation.CreationTime,
                    Sqe->Op.SetInformation.LastAccessTime,
                    Sqe->Op.SetInformation.LastWriteTime,
                    Sqe->Op.SetInformation.ChangeTime,
                    &OutCqe->Op.SetInformation.FileInfo);
                if (NT_SUCCESS(Status))
                    OutCqe->Flags |= FSP_RING_CQE_FLAG_HAS_FILE_INFO;
            }
            break;
        case 19/*FileAllocationInformation*/:
            if (0 != FileSystem->Interface->SetFileSize)
            {
                Status = FileSystem->Interface->SetFileSize(
                    FileSystem,
                    FileContext,
                    Sqe->Op.SetInformation.SizeOrAllocation,
                    TRUE,
                    &OutCqe->Op.SetInformation.FileInfo);
                if (NT_SUCCESS(Status))
                    OutCqe->Flags |= FSP_RING_CQE_FLAG_HAS_FILE_INFO;
            }
            break;
        case 20/*FileEndOfFileInformation*/:
            if (0 != FileSystem->Interface->SetFileSize)
            {
                Status = FileSystem->Interface->SetFileSize(
                    FileSystem,
                    FileContext,
                    Sqe->Op.SetInformation.SizeOrAllocation,
                    FALSE,
                    &OutCqe->Op.SetInformation.FileInfo);
                if (NT_SUCCESS(Status))
                    OutCqe->Flags |= FSP_RING_CQE_FLAG_HAS_FILE_INFO;
            }
            break;
        default:
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;
        }
    }
    else if (FspFsctlTransactQueryDirectoryKind == Sqe->Kind)
    {
        UINT64 AuxOff = Sqe->Op.QueryDirectory.AuxOffset;
        UINT32 AuxLen = Sqe->Op.QueryDirectory.AuxLength;
        UINT32 OutOff = Sqe->Op.QueryDirectory.OutputOffset;
        UINT32 OutLen = Sqe->Op.QueryDirectory.OutputLength;
        UINT32 PatOff = Sqe->Op.QueryDirectory.PatternOffset;
        UINT32 PatLen = Sqe->Op.QueryDirectory.PatternLength;
        UINT32 MrkOff = Sqe->Op.QueryDirectory.MarkerOffset;
        UINT32 MrkLen = Sqe->Op.QueryDirectory.MarkerLength;

        if (0 == FileSystem->Interface->ReadDirectory)
            Status = STATUS_INVALID_DEVICE_REQUEST;
        else if (AuxOff > Client->SectionSize || AuxLen > Client->SectionSize - AuxOff ||
                 OutOff > AuxLen || OutLen > AuxLen - OutOff ||
                 PatOff > AuxLen || PatLen > AuxLen - PatOff ||
                 MrkOff > AuxLen || MrkLen > AuxLen - MrkOff)
            Status = STATUS_INVALID_PARAMETER;
        else
        {
            UINT8 *AuxBase = Client->UserMapping + AuxOff;
            PWSTR Pattern = (0 < PatLen) ? (PWSTR)(AuxBase + PatOff) : 0;
            PWSTR Marker = (0 < MrkLen) ? (PWSTR)(AuxBase + MrkOff) : 0;
            PVOID OutBuf = (PVOID)(AuxBase + OutOff);

            if (0 != FileSystem->Interface->GetDirInfoByName &&
                0 != Pattern &&
                0 != (Sqe->Op.QueryDirectory.QueryFlags & FSP_RING_QDIR_FLAG_PATTERN_FILENAME))
            {
                Status = FspRingQueryDirByName(
                    FileSystem, FileContext, Pattern, OutBuf, OutLen, &BytesTransferred);
            }
            else
            {
                Status = FileSystem->Interface->ReadDirectory(
                    FileSystem, FileContext, Pattern, Marker, OutBuf, OutLen, &BytesTransferred);
            }
            if (NT_SUCCESS(Status))
            {
                OutCqe->BytesTransferred = BytesTransferred;
                OutCqe->IoStatus.Information = BytesTransferred;
            }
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
    FSP_RING_CQE *OutCqe,
    DWORD TlsIdx)
{
    FSP_RING_SQE_INFO Info;

    memset(OutCqe, 0, sizeof(*OutCqe));
    OutCqe->RequestId = Sqe->RequestId;
    OutCqe->Kind = Sqe->Kind;

    Info.RequestId = Sqe->RequestId;
    Info.QueueId = Queue->QueueId;
    Info.Kind = Sqe->Kind;
    Info.Flags = Sqe->Flags;
    Info.CallerPid = Sqe->CallerPid;
    Info.IoPriorityHint = Sqe->IoPriorityHint;
    Info.Reserved0[0] = Info.Reserved0[1] = Info.Reserved0[2] = 0;

    if (TLS_OUT_OF_INDEXES != TlsIdx)
        TlsSetValue(TlsIdx, &Info);

    if (!Queue->Client->NeedGuard)
        FspRingExecuteSqeBody(Queue, Sqe, OutCqe);
    else
        FspRingExecuteSqeGuarded(Queue, Sqe, OutCqe);

    if (TLS_OUT_OF_INDEXES != TlsIdx)
        TlsSetValue(TlsIdx, 0);
}

static BOOLEAN FspRingTryDispatchAsync(
    FSP_RING_USER_QUEUE *Queue,
    const FSP_RING_SQE *Sqe)
{
    FSP_RING_CLIENT *Client = Queue->Client;
    if (0 == Client->AsyncHandler)
        return FALSE;

    FSP_FILE_SYSTEM *FileSystem = Client->FileSystem;
    FSP_FSCTL_TRANSACT_FULL_CONTEXT FullCtx;
    FullCtx.UserContext = Sqe->UserContext;
    FullCtx.UserContext2 = Sqe->UserContext2;

    FSP_RING_ASYNC_CONTEXT Ctx;
    memset(&Ctx, 0, sizeof(Ctx));
    Ctx.Client = Client;
    Ctx.RequestId = Sqe->RequestId;
    Ctx.QueueId = Queue->QueueId;
    Ctx.Kind = Sqe->Kind;
    Ctx.Flags = Sqe->Flags;
    Ctx.CallerPid = Sqe->CallerPid;
    Ctx.IoPriorityHint = Sqe->IoPriorityHint;
    Ctx.FileContext = (0 == Sqe->UserContext && 0 == Sqe->UserContext2) ?
        0 : FspRingResolveFileContext(FileSystem, &FullCtx);

    if (FspFsctlTransactReadKind == Sqe->Kind)
    {
        UINT32 Len = Sqe->Op.Read.Length;
        UINT64 Off = Sqe->Op.Read.DataOffset;
        if (0 < Len && Off <= Client->SectionSize && Len <= Client->SectionSize - Off)
            Ctx.DataBuffer = Client->UserMapping + Off;
        Ctx.Offset = Sqe->Op.Read.Offset;
        Ctx.Length = Len;
        Ctx.Key = Sqe->Op.Read.Key;
    }
    else if (FspFsctlTransactWriteKind == Sqe->Kind)
    {
        UINT32 Len = Sqe->Op.Write.Length;
        UINT64 Off = Sqe->Op.Write.DataOffset;
        if (0 < Len && Off <= Client->SectionSize && Len <= Client->SectionSize - Off)
            Ctx.DataBuffer = Client->UserMapping + Off;
        Ctx.Offset = Sqe->Op.Write.Offset;
        Ctx.Length = Len;
        Ctx.Key = Sqe->Op.Write.Key;
        Ctx.ConstrainedIo = Sqe->Op.Write.ConstrainedIo;
    }
    else if (FspFsctlTransactSetInformationKind == Sqe->Kind)
    {
        Ctx.FileInformationClass = Sqe->Op.SetInformation.FileInformationClass;
        Ctx.Offset = Sqe->Op.SetInformation.SizeOrAllocation;
    }
    else if (FspFsctlTransactQueryDirectoryKind == Sqe->Kind)
    {
        UINT64 AuxOff = Sqe->Op.QueryDirectory.AuxOffset;
        UINT32 AuxLen = Sqe->Op.QueryDirectory.AuxLength;
        if (AuxOff <= Client->SectionSize && AuxLen <= Client->SectionSize - AuxOff)
        {
            UINT8 *AuxBase = Client->UserMapping + AuxOff;
            if (Sqe->Op.QueryDirectory.OutputOffset <= AuxLen &&
                Sqe->Op.QueryDirectory.OutputLength <= AuxLen - Sqe->Op.QueryDirectory.OutputOffset)
            {
                Ctx.DataBuffer = AuxBase + Sqe->Op.QueryDirectory.OutputOffset;
                Ctx.Length = Sqe->Op.QueryDirectory.OutputLength;
            }
            if (0 < Sqe->Op.QueryDirectory.PatternLength &&
                Sqe->Op.QueryDirectory.PatternOffset <= AuxLen &&
                Sqe->Op.QueryDirectory.PatternLength <= AuxLen - Sqe->Op.QueryDirectory.PatternOffset)
                Ctx.Pattern = (PWSTR)(AuxBase + Sqe->Op.QueryDirectory.PatternOffset);
            if (0 < Sqe->Op.QueryDirectory.MarkerLength &&
                Sqe->Op.QueryDirectory.MarkerOffset <= AuxLen &&
                Sqe->Op.QueryDirectory.MarkerLength <= AuxLen - Sqe->Op.QueryDirectory.MarkerOffset)
                Ctx.Marker = (PWSTR)(AuxBase + Sqe->Op.QueryDirectory.MarkerOffset);
            Ctx.QueryFlags = Sqe->Op.QueryDirectory.QueryFlags;
        }
    }

    return Client->AsyncHandler(Client, Sqe, &Ctx, Client->AsyncHandlerContext);
}

static DWORD WINAPI FspRingUserPumpThread(PVOID Param)
{
    FSP_RING_USER_QUEUE *Queue = (FSP_RING_USER_QUEUE *)Param;
    FSP_RING_CLIENT *Client = Queue->Client;
    const BOOLEAN AsyncMode = Client->AsyncMode;
    const DWORD SqeTlsIdx = FspRingGetSqeTlsIndex();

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
                UINT32 sqIdx = Queue->LocalSqHead & Client->SqMask;

                memcpy(&LocalSqe, &Queue->SqEntries[sqIdx], sizeof(LocalSqe));
                Queue->LocalSqHead++;

                /* 真异步模式：先推进 SqHead 交回槽位给内核继续发包，由 AsyncHandler 接管后任意线程乱序完成 */
                if (AsyncMode)
                {
                    FspRingPublishSqHead(Queue);
                    if (FspRingTryDispatchAsync(Queue, &LocalSqe))
                        continue;
                }

                FSP_RING_CQE LocalCqe;
                FspRingExecuteSqe(Queue, &LocalSqe, &LocalCqe, SqeTlsIdx);

                /* 同步模式本队列 CQ 仅由唯一泵线程独占写入，零 SRWLOCK 原子开销；仅异步模式持锁与外部线程互斥 */
                if (AsyncMode)
                {
                    AcquireSRWLockExclusive(&Queue->CqWriteLock);
                    if (!FspRingEnsureCqSpaceLocked(Queue, 1, TRUE))
                    {
                        ReleaseSRWLockExclusive(&Queue->CqWriteLock);
                        goto exit_loop;
                    }
                    FspRingPushCqe(Queue, &LocalCqe);
                    Unflushed++;
                    ReleaseSRWLockExclusive(&Queue->CqWriteLock);
                }
                else
                {
                    if (!FspRingEnsureCqSpaceLocked(Queue, 1, FALSE))
                        goto exit_loop;
                    FspRingPushCqe(Queue, &LocalCqe);
                    Unflushed++;
                }

                if (0 != Client->FaultInjectBadCqe && 0 == Client->FaultInjectedDone)
                {
                    FspRingInjectBadCqesOnce(Queue, &LocalCqe);
                    Unflushed = 0;
                }
                else if (Unflushed >= FSP_RING_USER_CQ_BATCH_FLUSH && (i + 1U) < avail)
                {
                    if (AsyncMode)
                    {
                        AcquireSRWLockExclusive(&Queue->CqWriteLock);
                        FspRingPublishCursors(Queue);
                        ReleaseSRWLockExclusive(&Queue->CqWriteLock);
                    }
                    else
                    {
                        FspRingPublishCursors(Queue);
                    }
                    NTSTATUS MidSt = FspRingFastDoorbellCall(
                        Client->VolumeHandle,
                        Queue->QueueId,
                        FSP_RING_DOORBELL_FLAG_DRAIN_CQ);
                    Unflushed = 0;
                    if (!NT_SUCCESS(MidSt))
                        goto exit_loop;
                }
            }

            if (AsyncMode)
            {
                AcquireSRWLockExclusive(&Queue->CqWriteLock);
                FspRingPublishCursors(Queue);
                ReleaseSRWLockExclusive(&Queue->CqWriteLock);
            }
            else
            {
                FspRingPublishCursors(Queue);
            }

            BOOLEAN Stopping =
                (0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0)) ||
                (FSP_RING_STATE_ACTIVE != ReadAcquire(&Queue->Header->KernelState));

            UINT32 DoorbellFlags = 0;
            if (0 < Unflushed || AsyncMode)
                DoorbellFlags |= FSP_RING_DOORBELL_FLAG_DRAIN_CQ;
            if (!Stopping)
                DoorbellFlags |= FSP_RING_DOORBELL_FLAG_WAIT_SQ;

            if (0 != DoorbellFlags)
            {
                NTSTATUS St = FspRingFastDoorbellCall(
                    Client->VolumeHandle,
                    Queue->QueueId,
                    DoorbellFlags);
                if (!NT_SUCCESS(St))
                    goto exit_loop;
            }

            continue;
        }

        if (0 != InterlockedCompareExchange(&Client->StopRequested, 0, 0) ||
            FSP_RING_STATE_ACTIVE != ReadAcquire(&Queue->Header->KernelState))
        {
            if (Queue->LocalSqHead != (UINT32)ReadAcquire(&Queue->Header->SqTail) &&
                FSP_RING_STATE_FAULTED != ReadAcquire(&Queue->Header->KernelState))
                continue;
            break;
        }

        NTSTATUS WaitSt = FspRingFastDoorbellCall(
            Client->VolumeHandle,
            Queue->QueueId,
            FSP_RING_DOORBELL_FLAG_WAIT_SQ);
        if (!NT_SUCCESS(WaitSt))
            break;
    }

exit_loop:
    InterlockedExchange(&Queue->Header->UserState, FSP_RING_USER_STOPPING);
    AcquireSRWLockExclusive(&Queue->CqWriteLock);
    FspRingPublishCursors(Queue);
    ReleaseSRWLockExclusive(&Queue->CqWriteLock);
    (VOID)FspRingFastDoorbellCall(
        Client->VolumeHandle,
        Queue->QueueId,
        FSP_RING_DOORBELL_FLAG_DRAIN_CQ);
    if (0 == InterlockedCompareExchange(&Client->StopRequested, 0, 0) &&
        FSP_RING_STATE_ACTIVE == ReadAcquire(&Queue->Header->KernelState))
    {
        InterlockedExchange(&Client->StopRequested, 1);
        (VOID)FspRingFastDoorbellCall(
            Client->VolumeHandle,
            FSP_RING_QUEUE_ALL,
            FSP_RING_DOORBELL_FLAG_BEGIN_DRAIN | FSP_RING_DOORBELL_FLAG_ALL_QUEUES);
    }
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
        InitializeSRWLock(&Client->Queues[q].CqWriteLock);
    }

    In.Version = FSP_RING_PROTOCOL_VERSION;
    In.Flags = 0;
    In.QueueCount = QueueCount;
    In.SqDepth = (0 != Config) ? Config->SqDepth : 0;
    In.CqDepth = (0 != Config) ? Config->CqDepth : 0;
    In.SmallSlotCount = (0 != Config) ? Config->SmallSlotCount : 0;
    In.LargeSlotCount = (0 != Config) ? Config->LargeSlotCount : 0;
    In.MaxPullBatch = (0 != Config) ? Config->MaxPullBatch : 0;
    In.AuxSlotCount = (0 != Config) ? Config->AuxSlotCount : 0;
    In.Reserved0 = 0;

    if (0 != Config)
    {
        Client->FaultInjectBadCqe = (LONG)Config->FaultInjectBadCqe;
        Client->AsyncHandler = Config->AsyncHandler;
        Client->AsyncHandlerContext = Config->AsyncHandlerContext;
        Client->AsyncMode = (0 != Config->AsyncHandler);
    }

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

    (VOID)FspRingGetSqeTlsIndex();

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
            NTSTATUS StopSt = FspRingClientStop(Client, 0);
            /* 若回滚停止已启动的泵线程超时，优先透传 STATUS_IO_TIMEOUT 阻止调用方继续释放仍被引用的宿主对象 */
            return !NT_SUCCESS(StopSt) ? StopSt : Err;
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
    }

    BOOLEAN AllExited = TRUE;
    if (0 != Client->Queues)
    {
        for (UINT32 q = 0; q < Client->QueueCount; q++)
        {
            if (0 != Client->Queues[q].PumpThread)
            {
                DWORD WaitRes = WaitForSingleObject(Client->Queues[q].PumpThread, 15000);
                if (WAIT_OBJECT_0 == WaitRes)
                {
                    CloseHandle(Client->Queues[q].PumpThread);
                    Client->Queues[q].PumpThread = 0;
                }
                else
                {
                    AllExited = FALSE;
                }
            }
        }
    }

    /* 严禁在泵线程尚未退出时解映射共享视图（防用户态 UAF 崩溃）：
     * 返回非 NT_SUCCESS 的 STATUS_IO_TIMEOUT（注意 STATUS_TIMEOUT 满足 NT_SUCCESS == TRUE） */
    if (!AllExited)
        return STATUS_IO_TIMEOUT;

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
    {
        NTSTATUS StopSt = FspRingClientStop(Client, 0);
        if (!NT_SUCCESS(StopSt))
            return;
    }

    if (0 != Client->Queues)
    {
        for (UINT32 q = 0; q < Client->QueueCount; q++)
        {
            if (0 != Client->Queues[q].PumpThread)
                return;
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

FSP_API NTSTATUS FspRingSubmitCqesAsync(
    FSP_RING_CLIENT *Client,
    UINT32 CqeQueueId,
    const FSP_RING_CQE *Cqes,
    UINT32 Count,
    BOOLEAN FlushDoorbell)
{
    if (0 == Client || !Client->Attached || 0 == Cqes || 0 == Count || CqeQueueId >= Client->QueueCount)
        return STATUS_INVALID_PARAMETER;
    /* 同步模式泵线程无锁写 CQ：拒绝外部异步提交以防并发写 CQ 游标竞争 */
    if (!Client->AsyncMode)
        return STATUS_INVALID_DEVICE_STATE;

    FSP_RING_USER_QUEUE *Queue = &Client->Queues[CqeQueueId];

    AcquireSRWLockExclusive(&Queue->CqWriteLock);
    if (0 == Queue->Header || 0 == Queue->CqEntries)
    {
        ReleaseSRWLockExclusive(&Queue->CqWriteLock);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    UINT32 Done = 0;
    while (Done < Count)
    {
        UINT32 Chunk = Count - Done;
        if (Chunk > Client->CqCapacity)
            Chunk = Client->CqCapacity;

        if (!FspRingEnsureCqSpaceLocked(Queue, Chunk, TRUE))
        {
            ReleaseSRWLockExclusive(&Queue->CqWriteLock);
            return STATUS_CANCELLED;
        }

        for (UINT32 i = 0; i < Chunk; i++)
            FspRingPushCqe(Queue, &Cqes[Done + i]);
        Done += Chunk;
        FspRingPublishCqTail(Queue);
    }

    ReleaseSRWLockExclusive(&Queue->CqWriteLock);

    if (FlushDoorbell)
    {
        return FspRingFastDoorbellCall(
            Client->VolumeHandle,
            CqeQueueId,
            FSP_RING_DOORBELL_FLAG_DRAIN_CQ);
    }
    return STATUS_SUCCESS;
}

FSP_API NTSTATUS FspRingCompleteAsync(
    FSP_RING_CLIENT *Client,
    UINT32 CqeQueueId,
    const FSP_RING_CQE *Cqe,
    BOOLEAN FlushDoorbell)
{
    return FspRingSubmitCqesAsync(Client, CqeQueueId, Cqe, 1, FlushDoorbell);
}

FSP_API BOOLEAN FspRingGetCurrentSqeInfo(FSP_RING_SQE_INFO *OutInfo)
{
    if (0 == OutInfo)
        return FALSE;

    DWORD TlsIdx = (DWORD)ReadAcquire((volatile LONG *)&g_FspRingSqeTlsIndex);
    if (TLS_OUT_OF_INDEXES == TlsIdx)
        return FALSE;

    const FSP_RING_SQE_INFO *Info = (const FSP_RING_SQE_INFO *)TlsGetValue(TlsIdx);
    if (0 == Info)
        return FALSE;

    memcpy(OutInfo, Info, sizeof(*OutInfo));
    return TRUE;
}

FSP_API NTSTATUS FspFileSystemInvalidateFileCache(
    FSP_FILE_SYSTEM *FileSystem,
    const FSP_INVALIDATE_FILE_CACHE_IN *In,
    FSP_INVALIDATE_FILE_CACHE_OUT *Out)
{
    if (0 == FileSystem || 0 == In || INVALID_HANDLE_VALUE == FileSystem->VolumeHandle || 0 == FileSystem->VolumeHandle)
        return STATUS_INVALID_PARAMETER;

    FSP_INVALIDATE_FILE_CACHE_OUT LocalOut;
    memset(&LocalOut, 0, sizeof(LocalOut));
    DWORD Bytes = 0;

    NTSTATUS Status = FspRingDeviceIoControlSync(
        FileSystem->VolumeHandle,
        FSP_IOCTL_INVALIDATE_FILE_CACHE,
        (PVOID)In, sizeof(*In),
        &LocalOut, sizeof(LocalOut),
        &Bytes);
    if (NT_SUCCESS(Status) && 0 != Out && Bytes >= sizeof(LocalOut))
        memcpy(Out, &LocalOut, sizeof(*Out));
    return Status;
}

FSP_API NTSTATUS FspFileSystemGetVolDiagSnapshot(
    FSP_FILE_SYSTEM *FileSystem,
    FSP_VOL_DIAG_SNAPSHOT *Snapshot)
{
    if (0 == FileSystem || 0 == Snapshot || INVALID_HANDLE_VALUE == FileSystem->VolumeHandle || 0 == FileSystem->VolumeHandle)
        return STATUS_INVALID_PARAMETER;

    DWORD Bytes = 0;
    return FspRingDeviceIoControlSync(
        FileSystem->VolumeHandle,
        FSP_IOCTL_VOL_DIAG_SNAPSHOT,
        0, 0,
        Snapshot, sizeof(*Snapshot),
        &Bytes);
}
