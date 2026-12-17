/**
 * @file sys/fsctl.c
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

#ifndef FSCTL_DUPLICATE_EXTENTS_TO_FILE
#define FSCTL_DUPLICATE_EXTENTS_TO_FILE \
    CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 209, METHOD_BUFFERED, FILE_WRITE_DATA)
typedef struct _DUPLICATE_EXTENTS_DATA
{
    HANDLE FileHandle;
    LARGE_INTEGER SourceFileOffset;
    LARGE_INTEGER TargetFileOffset;
    LARGE_INTEGER ByteCount;
} DUPLICATE_EXTENTS_DATA, *PDUPLICATE_EXTENTS_DATA;
#endif

#ifndef FSCTL_DUPLICATE_EXTENTS_TO_FILE_EX
#define FSCTL_DUPLICATE_EXTENTS_TO_FILE_EX \
    CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 229, METHOD_BUFFERED, FILE_WRITE_DATA)
typedef struct _DUPLICATE_EXTENTS_DATA_EX
{
    SIZE_T Size;
    HANDLE FileHandle;
    LARGE_INTEGER SourceFileOffset;
    LARGE_INTEGER TargetFileOffset;
    LARGE_INTEGER ByteCount;
    ULONG Flags;
} DUPLICATE_EXTENTS_DATA_EX, *PDUPLICATE_EXTENTS_DATA_EX;
#endif

static NTSTATUS FspFsctlFileSystemControl(
    PDEVICE_OBJECT FsctlDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static NTSTATUS FspFsvolFileSystemControlReparsePoint(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp,
    BOOLEAN IsWrite);
static NTSTATUS FspFsvolFileSystemControlReparsePointComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response,
    BOOLEAN IsWrite);
static NTSTATUS FspFsvolFileSystemControlDuplicateExtents(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp,
    BOOLEAN IsEx);
static NTSTATUS FspFsvolFileSystemControlDuplicateExtentsComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response);
static NTSTATUS FspFsvolFileSystemControlSetSparse(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static NTSTATUS FspFsvolFileSystemControlSetSparseComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response);
static NTSTATUS FspFsvolFileSystemControlSetZeroData(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static NTSTATUS FspFsvolFileSystemControlSetZeroDataComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response);
static NTSTATUS FspFsvolFileSystemControlQueryAllocatedRanges(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static NTSTATUS FspFsvolFileSystemControlQueryAllocatedRangesComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response);
static NTSTATUS FspFsvolFileSystemControlOplock(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static IO_COMPLETION_ROUTINE FspFsvolFileSystemControlOplockCompletion;
static WORKER_THREAD_ROUTINE FspFsvolFileSystemControlOplockCompletionWork;
static NTSTATUS FspFsvolFileSystemControlQueryPersistentVolumeState(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static NTSTATUS FspFsvolFileSystemControlGetStatistics(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static NTSTATUS FspFsvolFileSystemControlGetRetrievalPointers(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
static NTSTATUS FspFsvolFileSystemControl(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp);
FSP_IOCMPL_DISPATCH FspFsvolFileSystemControlComplete;
static FSP_IOP_REQUEST_FINI FspFsvolFileSystemControlRequestFini;
FSP_DRIVER_DISPATCH FspFileSystemControl;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, FspFsctlFileSystemControl)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlReparsePoint)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlReparsePointComplete)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlDuplicateExtents)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlDuplicateExtentsComplete)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlSetSparse)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlSetSparseComplete)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlSetZeroData)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlSetZeroDataComplete)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlQueryAllocatedRanges)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlQueryAllocatedRangesComplete)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlOplock)
// !#pragma alloc_text(PAGE, FspFsvolFileSystemControlOplockCompletion)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlOplockCompletionWork)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlQueryPersistentVolumeState)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlGetStatistics)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlGetRetrievalPointers)
#pragma alloc_text(PAGE, FspFsvolFileSystemControl)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlComplete)
#pragma alloc_text(PAGE, FspFsvolFileSystemControlRequestFini)
#pragma alloc_text(PAGE, FspFileSystemControl)
#endif

enum
{
    RequestFileNode                     = 0,
    RequestSrcFileNode                  = 1,
    RequestSrcFileObject                = 2,
    RequestLockMode                     = 3, /* 0=FspFileNode标准单锁; 1=DuplicateExtents裸双节点锁 */
};

static VOID FspFsctlAcquireNodeFullRaw(FSP_FILE_NODE *FileNode)
{
    ExAcquireResourceExclusiveLite(FileNode->Header.Resource, TRUE);
    ExAcquireResourceExclusiveLite(FileNode->Header.PagingIoResource, TRUE);
}

static VOID FspFsctlSetNodeFullOwnerRaw(FSP_FILE_NODE *FileNode, PVOID Owner)
{
    PVOID OwnerTag = (PVOID)((UINT_PTR)Owner | 3);
    ExSetResourceOwnerPointer(FileNode->Header.Resource, OwnerTag);
    ExSetResourceOwnerPointer(FileNode->Header.PagingIoResource, OwnerTag);
}

static VOID FspFsctlReleaseNodeFullRaw(FSP_FILE_NODE *FileNode)
{
    ExReleaseResourceLite(FileNode->Header.PagingIoResource);
    ExReleaseResourceLite(FileNode->Header.Resource);
}

static VOID FspFsctlReleaseNodeFullOwnerRaw(FSP_FILE_NODE *FileNode, PVOID Owner)
{
    PVOID OwnerTag = (PVOID)((UINT_PTR)Owner | 3);
    ExReleaseResourceForThreadLite(FileNode->Header.PagingIoResource, (ERESOURCE_THREAD)OwnerTag);
    ExReleaseResourceForThreadLite(FileNode->Header.Resource, (ERESOURCE_THREAD)OwnerTag);
}

static NTSTATUS FspFsctlFlushRangeChunks(
    FSP_FILE_NODE *FileNode,
    UINT64 Offset,
    UINT64 Length,
    BOOLEAN FlushAndPurge)
{
    if (0 == FileNode->NonPaged->SectionObjectPointers.DataSectionObject &&
        0 == FileNode->NonPaged->SectionObjectPointers.SharedCacheMap)
        return STATUS_SUCCESS;

    if (0 == Length)
        return FspFileNodeFlushAndPurgeCache(FileNode, Offset, 0, FlushAndPurge);

    UINT64 CurOff = Offset;
    UINT64 Remain = Length;
    while (0 < Remain)
    {
        ULONG Chunk = (Remain > 0x40000000ULL) ? 0x40000000UL : (ULONG)Remain;
        NTSTATUS Status = FspFileNodeFlushAndPurgeCache(FileNode, CurOff, Chunk, FlushAndPurge);
        if (!NT_SUCCESS(Status))
            return Status;
        CurOff += Chunk;
        Remain -= Chunk;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS FspFsctlFileSystemControl(
    PDEVICE_OBJECT FsctlDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    NTSTATUS Result = STATUS_INVALID_DEVICE_REQUEST;
    switch (IrpSp->MinorFunction)
    {
    case IRP_MN_USER_FS_REQUEST:
        switch (IrpSp->Parameters.FileSystemControl.FsControlCode)
        {
        case FSP_FSCTL_MOUNTDEV:
            if (0 != IrpSp->FileObject->FsContext2)
                Result = FspVolumeMakeMountdev(FsctlDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_MOUNTMGR:
            if (0 != IrpSp->FileObject->FsContext2)
                Result = FspVolumeUseMountmgr(FsctlDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_VOLUME_NAME:
            if (0 != IrpSp->FileObject->FsContext2)
                Result = FspVolumeGetName(FsctlDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_VOLUME_LIST:
            Result = FspVolumeGetNameList(FsctlDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_TRANSACT:
        case FSP_FSCTL_TRANSACT_BATCH:
        case FSP_FSCTL_TRANSACT_INTERNAL:
            if (0 != IrpSp->FileObject->FsContext2)
                Result = FspVolumeTransact(FsctlDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_STOP:
        case FSP_FSCTL_STOP0:
            /* Fix GitHub issue #369
             *
             * The original WinFsp protocol for shutting down a file system was to issue
             * an FSP_FSCTL_STOP control code to the fsctl device. This would set the IOQ
             * to the "stopped" state and would also cancel all active IRP's. Cancelation
             * of IRP's would sometimes free buffers that may have still been in use by
             * the user mode file system threads; hence access violation.
             *
             * To fix this problem a new control code FSP_FSCTL_STOP0 is introduced. The
             * new file system shutdown protocol is backwards compatible with the original
             * one and works as follows:
             *
             * - First the file system process issues an FSP_FSCTL_STOP0 control code which
             * sets the IOQ to the "stopped" state but does NOT cancel IRP's.
             *
             * - Then the file system process waits for its dispatcher threads to complete
             * (see FspFileSystemStopDispatcher).
             *
             * - Finally the file system process issues an FSP_FSCTL_STOP control code
             * which stops the (already stopped) IOQ and cancels all IRP's.
             */
            if (0 != IrpSp->FileObject->FsContext2)
                Result = FspVolumeStop(FsctlDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_NOTIFY:
            if (0 != IrpSp->FileObject->FsContext2)
                Result = FspVolumeNotify(FsctlDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_UNLOAD:
            Result = FspDriverUnload(FsctlDeviceObject, Irp, IrpSp);
            break;
        default:
            if (CTL_CODE(0, 0xC00, 0, 0) ==
                (IrpSp->Parameters.FileSystemControl.FsControlCode & CTL_CODE(0, 0xC00, 0, 0)))
            {
                if (0 != IrpSp->FileObject->FsContext2)
                    Result = FspVolumeTransactFsext(FsctlDeviceObject, Irp, IrpSp);
            }
            break;
        }
        break;
    case IRP_MN_MOUNT_VOLUME:
        Result = FspVolumeMount(FsctlDeviceObject, Irp, IrpSp);
        break;
    }

    return Result;
}

static NTSTATUS FspFsvolFileSystemControlReparsePoint(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp,
    BOOLEAN IsWrite)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension = FspFsvolDeviceExtension(FsvolDeviceObject);
    PFILE_OBJECT FileObject = IrpSp->FileObject;

    /* do we support reparse points? */
    if (!FsvolDeviceExtension->VolumeParams.ReparsePoints)
        return STATUS_INVALID_DEVICE_REQUEST;

    /* is this a valid FileObject? */
    if (!FspFileNodeIsValid(FileObject->FsContext))
        return STATUS_INVALID_PARAMETER;

    NTSTATUS Result;
    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    FSP_FILE_DESC *FileDesc = FileObject->FsContext2;
    ULONG FsControlCode = IrpSp->Parameters.FileSystemControl.FsControlCode;
    PVOID InputBuffer = Irp->AssociatedIrp.SystemBuffer;
    PVOID OutputBuffer = Irp->UserBuffer;
    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    PREPARSE_DATA_BUFFER ReparseData;
    PWSTR ReparseTargetPath;
    USHORT ReparseTargetPathLength;
    UINT16 TargetOnFileSystem = 0;
    FSP_FSCTL_TRANSACT_REQ *Request;

    ASSERT(FileNode == FileDesc->FileNode);

    if (IsWrite)
    {
        ASSERT(
            FSCTL_SET_REPARSE_POINT == FsControlCode ||
            FSCTL_DELETE_REPARSE_POINT == FsControlCode);

        if (0 == InputBuffer || 0 == InputBufferLength)
            return STATUS_INVALID_BUFFER_SIZE;

        if (0 != OutputBufferLength)
            return STATUS_INVALID_PARAMETER;

        ReparseData = (PREPARSE_DATA_BUFFER)InputBuffer;

        if (FSCTL_SET_REPARSE_POINT == FsControlCode)
        {
            if (FSP_FSCTL_TRANSACT_REQ_BUFFER_SIZEMAX - (FileNode->FileName.Length + sizeof(WCHAR)) <
                    InputBufferLength)
                return STATUS_IO_REPARSE_DATA_INVALID;

            Result = FsRtlValidateReparsePointBuffer(InputBufferLength, InputBuffer);
            if (!NT_SUCCESS(Result))
                return Result;
        }
        else
        {
            if ((ULONG)FIELD_OFFSET(REPARSE_DATA_BUFFER, GenericReparseBuffer) != InputBufferLength &&
                (ULONG)FIELD_OFFSET(REPARSE_GUID_DATA_BUFFER, GenericReparseBuffer) != InputBufferLength)
                return STATUS_IO_REPARSE_DATA_INVALID;

            if (0 != ReparseData->ReparseDataLength)
                return STATUS_IO_REPARSE_DATA_INVALID;

            if (IO_REPARSE_TAG_RESERVED_ZERO == ReparseData->ReparseTag ||
                IO_REPARSE_TAG_RESERVED_ONE == ReparseData->ReparseTag)
                return STATUS_IO_REPARSE_TAG_INVALID;

            if (!IsReparseTagMicrosoft(ReparseData->ReparseTag) &&
                (ULONG)FIELD_OFFSET(REPARSE_GUID_DATA_BUFFER, GenericReparseBuffer) != InputBufferLength)
                return STATUS_IO_REPARSE_DATA_INVALID;
        }

        /* NTFS seems to require one of these rights to allow FSCTL_{SET,DELETE}_REPARSE_POINT */
        if (!FlagOn(FileDesc->GrantedAccess,
            FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES))
            return STATUS_ACCESS_DENIED;

        if (IO_REPARSE_TAG_SYMLINK == ReparseData->ReparseTag)
        {
            /* NTFS severely limits symbolic links; we will not do that unless our file system asks */
            if (FsvolDeviceExtension->VolumeParams.ReparsePointsAccessCheck)
            {
                if (KernelMode != Irp->RequestorMode &&
                    !SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_CREATE_SYMBOLIC_LINK_PRIVILEGE),
                        UserMode))
                    return STATUS_PRIVILEGE_NOT_HELD;
            }

            ReparseTargetPath = ReparseData->SymbolicLinkReparseBuffer.PathBuffer +
                ReparseData->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR);
            ReparseTargetPathLength = ReparseData->SymbolicLinkReparseBuffer.SubstituteNameLength;

            /* is this an absolute path? determine if target resides on same device as link */
            if (!FlagOn(ReparseData->SymbolicLinkReparseBuffer.Flags, SYMLINK_FLAG_RELATIVE) &&
                ReparseTargetPathLength >= sizeof(WCHAR) && L'\\' == ReparseTargetPath[0])
            {
                UNICODE_STRING TargetObjectName;
                PDEVICE_OBJECT TargetDeviceObject;
                PFILE_OBJECT TargetFileObject;
                ULONG TargetFileNameIndex;
                ULONG32 TargetProviderId;
                FSRTL_MUP_PROVIDER_INFO_LEVEL_1 ProviderInfo;
                ULONG ProviderInfoSize;

                TargetObjectName.Length = TargetObjectName.MaximumLength = ReparseTargetPathLength;
                TargetObjectName.Buffer = ReparseTargetPath;

                /* get a pointer to the target device */
                Result = FspGetDeviceObjectPointer(&TargetObjectName, FILE_READ_DATA,
                    &TargetFileNameIndex, &TargetFileObject, &TargetDeviceObject);
                if (!NT_SUCCESS(Result))
                    goto target_check_exit;

                /* is the target device the same as ours? */
                if (TargetFileNameIndex < ReparseTargetPathLength &&
                    IoGetRelatedDeviceObject(FileObject) == TargetDeviceObject)
                {
                    if (0 == FsvolDeviceExtension->VolumePrefix.Length)
                        /* not going thru MUP: DONE! */
                        TargetOnFileSystem = (UINT16)TargetFileNameIndex;
                    else
                    {
                        /* going thru MUP cases: \Device\Volume{GUID} and \??\UNC\{VolumePrefix} */
                        ProviderInfoSize = sizeof ProviderInfo;
                        Result = FsRtlMupGetProviderInfoFromFileObject(TargetFileObject, 1,
                            &ProviderInfo, &ProviderInfoSize);
                        if (NT_SUCCESS(Result))
                        {
                            /* case \Device\Volume{GUID}: is the targer provider id same as ours? */

                            TargetProviderId = ProviderInfo.ProviderId;

                            ProviderInfoSize = sizeof ProviderInfo;
                            Result = FsRtlMupGetProviderInfoFromFileObject(FileObject, 1,
                                &ProviderInfo, &ProviderInfoSize);
                            if (!NT_SUCCESS(Result))
                                goto target_check_exit;

                            if (ProviderInfo.ProviderId == TargetProviderId)
                                TargetOnFileSystem = (UINT16)TargetFileNameIndex;
                        }
                        else
                        {
                            /* case \??\UNC\{VolumePrefix}: is the target volume prefix same as ours? */

                            TargetObjectName.Length = TargetObjectName.MaximumLength =
                                FsvolDeviceExtension->VolumePrefix.Length;
                            TargetObjectName.Buffer = ReparseTargetPath +
                                TargetFileNameIndex / sizeof(WCHAR);

                            TargetFileNameIndex += FsvolDeviceExtension->VolumePrefix.Length;

                            if (TargetFileNameIndex < ReparseTargetPathLength &&
                                FspFsvolDeviceVolumePrefixInString(FsvolDeviceObject, &TargetObjectName))
                                TargetOnFileSystem = (UINT16)TargetFileNameIndex;
                        }
                    }
                }

                ObDereferenceObject(TargetFileObject);

            target_check_exit:
                ;
            }
        }

        FspFileNodeAcquireExclusive(FileNode, Full);
    }
    else
    {
        ASSERT(FSCTL_GET_REPARSE_POINT == FsControlCode);

        if (0 != InputBufferLength)
            return STATUS_INVALID_PARAMETER;

        if (0 == OutputBuffer || 0 == OutputBufferLength)
            return STATUS_INVALID_USER_BUFFER;

        /*
         * NtFsControlFile (IopXxxControlFile) will setup Irp->AssociatedIrp.SystemBuffer
         * with enough space for either InputBufferLength or OutputBufferLength. There is
         * no need to call FspBufferUserBuffer ourselves.
         */

        FspFileNodeAcquireShared(FileNode, Full);
    }

    Result = FspIopCreateRequestEx(Irp, &FileNode->FileName, IsWrite ? InputBufferLength : 0,
        FspFsvolFileSystemControlRequestFini, &Request);
    if (!NT_SUCCESS(Result))
    {
        FspFileNodeRelease(FileNode, Full);
        return Result;
    }

    Request->Kind = FspFsctlTransactFileSystemControlKind;
    Request->Req.FileSystemControl.UserContext = FileNode->UserContext;
    Request->Req.FileSystemControl.UserContext2 = FileDesc->UserContext2;
    Request->Req.FileSystemControl.FsControlCode = FsControlCode;
    if (IsWrite)
    {
        Request->Req.FileSystemControl.Buffer.Offset = Request->FileName.Size;
        Request->Req.FileSystemControl.Buffer.Size = (UINT16)InputBufferLength;
        RtlCopyMemory(Request->Buffer + Request->Req.FileSystemControl.Buffer.Offset,
            InputBuffer, InputBufferLength);

        Request->Req.FileSystemControl.TargetOnFileSystem = TargetOnFileSystem;
    }

    FspFileNodeSetOwner(FileNode, Full, Request);
    FspIopRequestContext(Request, RequestFileNode) = FileNode;

    return FSP_STATUS_IOQ_POST;
}

static NTSTATUS FspFsvolFileSystemControlReparsePointComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response,
    BOOLEAN IsWrite)
{
    PAGED_CODE();

    if (IsWrite)
    {
        PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
        PFILE_OBJECT FileObject = IrpSp->FileObject;
        FSP_FILE_NODE *FileNode = FileObject->FsContext;
        FSP_FILE_DESC *FileDesc = IrpSp->FileObject->FsContext2;

        ASSERT(FileNode == FileDesc->FileNode);

        FspFileNodeInvalidateFileInfo(FileNode);

        FileDesc->DidSetReparsePoint = TRUE;
        FileDesc->DidSetMetadata = TRUE;

        return STATUS_SUCCESS;
    }

    NTSTATUS Result;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PVOID OutputBuffer = Irp->AssociatedIrp.SystemBuffer;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;

    if (Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset +
        Response->Rsp.FileSystemControl.Buffer.Size > (PUINT8)Response + Response->Size)
        return STATUS_IO_REPARSE_DATA_INVALID;

    Result = FsRtlValidateReparsePointBuffer(Response->Rsp.FileSystemControl.Buffer.Size,
        (PVOID)(Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset));
    if (!NT_SUCCESS(Result))
        return Result;

    if (Response->Rsp.FileSystemControl.Buffer.Size > OutputBufferLength)
        return STATUS_BUFFER_TOO_SMALL;

    RtlCopyMemory(OutputBuffer, Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset,
        Response->Rsp.FileSystemControl.Buffer.Size);

    Irp->IoStatus.Information = Response->Rsp.FileSystemControl.Buffer.Size;

    return STATUS_SUCCESS;
}

typedef struct
{
    PDEVICE_OBJECT FsvolDeviceObject;
    WORK_QUEUE_ITEM WorkItem;
} FSP_FSVOL_FILESYSTEM_CONTROL_OPLOCK_COMPLETION_CONTEXT;

static NTSTATUS FspFsvolFileSystemControlOplock(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    PFILE_OBJECT FileObject = IrpSp->FileObject;

    /* is this a valid FileObject? */
    if (!FspFileNodeIsValid(FileObject->FsContext))
        return STATUS_INVALID_DEVICE_REQUEST;

    NTSTATUS Result;
    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    ULONG FsControlCode = IrpSp->Parameters.FileSystemControl.FsControlCode;
    PVOID InputBuffer = Irp->AssociatedIrp.SystemBuffer;
    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    ULONG OplockCount;
    FSP_FSVOL_FILESYSTEM_CONTROL_OPLOCK_COMPLETION_CONTEXT *CompletionContext;

    /*
     * As per FastFat:
     *
     * We grab the Fcb exclusively for oplock requests, shared for oplock
     * break acknowledgement.
     */

    switch (FsControlCode)
    {
    case FSCTL_REQUEST_OPLOCK:
        if (sizeof(REQUEST_OPLOCK_INPUT_BUFFER) > InputBufferLength ||
            sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER) > OutputBufferLength)
            return STATUS_BUFFER_TOO_SMALL;
        if (FlagOn(((PREQUEST_OPLOCK_INPUT_BUFFER)InputBuffer)->Flags,
            REQUEST_OPLOCK_INPUT_FLAG_REQUEST))
            goto exclusive;
        if (FlagOn(((PREQUEST_OPLOCK_INPUT_BUFFER)InputBuffer)->Flags,
            REQUEST_OPLOCK_INPUT_FLAG_ACK))
            goto shared;

        /* one of REQUEST_OPLOCK_INPUT_FLAG_REQUEST or REQUEST_OPLOCK_INPUT_FLAG_ACK required */
        return STATUS_INVALID_PARAMETER;

    case FSCTL_REQUEST_OPLOCK_LEVEL_1:
    case FSCTL_REQUEST_OPLOCK_LEVEL_2:
    case FSCTL_REQUEST_BATCH_OPLOCK:
    case FSCTL_REQUEST_FILTER_OPLOCK:
    exclusive:
        FspFileNodeAcquireExclusive(FileNode, Main);
        if (!FsRtlOplockIsSharedRequest(Irp))
        {
            FspFsvolDeviceLockContextTable(FsvolDeviceObject);
            OplockCount = FileNode->HandleCount;
            FspFsvolDeviceUnlockContextTable(FsvolDeviceObject);
        }
        else
            OplockCount = FsRtlAreThereCurrentOrInProgressFileLocks(&FileNode->FileLock);
        break;

    case FSCTL_OPLOCK_BREAK_ACKNOWLEDGE:
    case FSCTL_OPBATCH_ACK_CLOSE_PENDING:
    case FSCTL_OPLOCK_BREAK_NOTIFY:
    case FSCTL_OPLOCK_BREAK_ACK_NO_2:
    shared:
        FspFileNodeAcquireShared(FileNode, Main);
        OplockCount = 0;
        break;

    default:
        ASSERT(0);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    /*
     * The FileNode is acquired exclusive or shared.
     * Make sure to release it before exiting!
     */

    if (FSCTL_REQUEST_FILTER_OPLOCK == FsControlCode ||
        FSCTL_REQUEST_BATCH_OPLOCK == FsControlCode ||
        (FSCTL_REQUEST_OPLOCK == FsControlCode &&
            FlagOn(((PREQUEST_OPLOCK_INPUT_BUFFER)InputBuffer)->RequestedOplockLevel,
                OPLOCK_LEVEL_CACHE_HANDLE)))
    {
        BOOLEAN DeletePending;

        DeletePending = FspFileNodeDeletePending(FileNode);
        if (DeletePending)
        {
            Result = STATUS_DELETE_PENDING;
            goto unlock_exit;
        }
    }

    /*
     * This IRP will be completed by the FSRTL package and therefore
     * we will have no chance to do our normal IRP completion processing.
     * Hook the IRP completion and perform the IRP completion processing
     * there.
     */

    CompletionContext = FspAllocNonPaged(sizeof *CompletionContext);
    if (0 == CompletionContext)
    {
        Result = STATUS_INSUFFICIENT_RESOURCES;
        goto unlock_exit;
    }
    CompletionContext->FsvolDeviceObject = FsvolDeviceObject;
    ExInitializeWorkItem(&CompletionContext->WorkItem,
        FspFsvolFileSystemControlOplockCompletionWork, CompletionContext);

    Result = FspIrpHook(Irp, FspFsvolFileSystemControlOplockCompletion, CompletionContext);
    if (!NT_SUCCESS(Result))
    {
        FspFree(CompletionContext);
        goto unlock_exit;
    }

    /*
     * FspOplockFsctrl takes ownership of the IRP under all circumstances.
     */

    IoSetTopLevelIrp(0);

    Result = FspFileNodeOplockFsctl(FileNode, Irp, OplockCount);

    FspFileNodeRelease(FileNode, Main);

    return Result | FSP_STATUS_IGNORE_BIT;

unlock_exit:
    FspFileNodeRelease(FileNode, Main);

    return Result;
}

static NTSTATUS FspFsvolFileSystemControlOplockCompletion(
    PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    // !PAGED_CODE();

    FSP_FSVOL_FILESYSTEM_CONTROL_OPLOCK_COMPLETION_CONTEXT *CompletionContext =
        FspIrpHookContext(Context);
    ExQueueWorkItem(&CompletionContext->WorkItem, DelayedWorkQueue);

    return FspIrpHookNext(DeviceObject, Irp, Context);
}

static VOID FspFsvolFileSystemControlOplockCompletionWork(PVOID Context)
{
    PAGED_CODE();

    FSP_FSVOL_FILESYSTEM_CONTROL_OPLOCK_COMPLETION_CONTEXT *CompletionContext = Context;
    FspDeviceDereference(CompletionContext->FsvolDeviceObject);
    FspFree(CompletionContext);
}

static NTSTATUS FspFsvolFileSystemControlQueryPersistentVolumeState(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    PFILE_FS_PERSISTENT_VOLUME_INFORMATION Info;

    if (0 == Buffer)
        return STATUS_INVALID_PARAMETER;

    if (sizeof(FILE_FS_PERSISTENT_VOLUME_INFORMATION) > InputBufferLength ||
        sizeof(FILE_FS_PERSISTENT_VOLUME_INFORMATION) > OutputBufferLength)
        return STATUS_BUFFER_TOO_SMALL;

    Info = Buffer;
    if (1 != Info->Version ||
        !FlagOn(Info->FlagMask, PERSISTENT_VOLUME_STATE_SHORT_NAME_CREATION_DISABLED))
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(Info, sizeof(FILE_FS_PERSISTENT_VOLUME_INFORMATION));
    Info->VolumeFlags = PERSISTENT_VOLUME_STATE_SHORT_NAME_CREATION_DISABLED;

    Irp->IoStatus.Information = sizeof(FILE_FS_PERSISTENT_VOLUME_INFORMATION);

    return STATUS_SUCCESS;
}

static NTSTATUS FspFsvolFileSystemControlGetStatistics(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    NTSTATUS Result;
    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension = FspFsvolDeviceExtension(FsvolDeviceObject);
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    ULONG Length = IrpSp->Parameters.FileSystemControl.OutputBufferLength;

    Result = FspStatisticsCopy(FsvolDeviceExtension->Statistics, Buffer, &Length);

    Irp->IoStatus.Information = Length;

    return Result;
}

static NTSTATUS FspFsvolFileSystemControlGetRetrievalPointers(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    /*
     * FSCTL_GET_RETRIEVAL_POINTERS is normally used for defragmentation support,
     * which WinFsp does NOT support. However some tools (notably IFSTEST) use it
     * to determine whether files are "resident" or "non-resident" which is an NTFS
     * concept. To support such tools we respond in a manner that indicates that
     * WinFsp files are always non-resident.
     */

    PAGED_CODE();

    PFILE_OBJECT FileObject = IrpSp->FileObject;

    /* is this a valid FileObject? */
    if (!FspFileNodeIsValid(FileObject->FsContext))
        return STATUS_INVALID_DEVICE_REQUEST;

    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension = FspFsvolDeviceExtension(FsvolDeviceObject);
    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    PSTARTING_VCN_INPUT_BUFFER InputBuffer = IrpSp->Parameters.FileSystemControl.Type3InputBuffer;
    PRETRIEVAL_POINTERS_BUFFER OutputBuffer = Irp->UserBuffer;
    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    STARTING_VCN_INPUT_BUFFER StartingVcn;
    RETRIEVAL_POINTERS_BUFFER RetrievalPointers;
    UINT64 AllocationUnit;

    if (0 == InputBuffer || 0 == OutputBuffer)
        return STATUS_INVALID_PARAMETER;

    if (sizeof(STARTING_VCN_INPUT_BUFFER) > InputBufferLength ||
        sizeof(RETRIEVAL_POINTERS_BUFFER) > OutputBufferLength)
        return STATUS_BUFFER_TOO_SMALL;

    if (UserMode == Irp->RequestorMode)
    {
        try
        {
            ProbeForRead(InputBuffer, InputBufferLength, sizeof(UCHAR)/*FastFat*/);
            StartingVcn = *InputBuffer;
        }
        except (EXCEPTION_EXECUTE_HANDLER)
        {
            return GetExceptionCode();
        }
    }
    else
        StartingVcn = *InputBuffer;

    RetrievalPointers.ExtentCount = 1;
    RetrievalPointers.StartingVcn.QuadPart = 0;
    RetrievalPointers.Extents[0].NextVcn.QuadPart = 0;
    RetrievalPointers.Extents[0].Lcn.QuadPart = -1LL;

    AllocationUnit = FsvolDeviceExtension->VolumeParams.SectorSize *
        FsvolDeviceExtension->VolumeParams.SectorsPerAllocationUnit;

    FspFileNodeAcquireShared(FileNode, Main);
    RetrievalPointers.Extents[0].NextVcn.QuadPart =
        FileNode->Header.AllocationSize.QuadPart / AllocationUnit;
    FspFileNodeRelease(FileNode, Main);

    if (StartingVcn.StartingVcn.QuadPart > RetrievalPointers.Extents[0].NextVcn.QuadPart)
        return STATUS_END_OF_FILE;

    if (UserMode == Irp->RequestorMode)
    {
        try
        {
            ProbeForWrite(OutputBuffer, OutputBufferLength, sizeof(UCHAR)/*FastFat*/);
            *OutputBuffer = RetrievalPointers;
        }
        except (EXCEPTION_EXECUTE_HANDLER)
        {
            return GetExceptionCode();
        }
    }
    else
        *OutputBuffer = RetrievalPointers;

    Irp->IoStatus.Information = sizeof RetrievalPointers;

    return STATUS_SUCCESS;
}

static NTSTATUS FspFsvolFileSystemControlDuplicateExtents(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp,
    BOOLEAN IsEx)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!FsvolDeviceExtension->VolumeParams.SupportsExtentAndSparseFsctl)
        return STATUS_INVALID_DEVICE_REQUEST;

    PFILE_OBJECT DstFileObject = IrpSp->FileObject;
    if (!FspFileNodeIsValid(DstFileObject->FsContext))
        return STATUS_INVALID_PARAMETER;

    FSP_FILE_NODE *DstFileNode = DstFileObject->FsContext;
    FSP_FILE_DESC *DstFileDesc = DstFileObject->FsContext2;
    ASSERT(DstFileNode == DstFileDesc->FileNode);

    if (DstFileNode->IsDirectory || 0 != DstFileNode->MainFileNode)
        return STATUS_INVALID_PARAMETER;
    if (!FlagOn(DstFileDesc->GrantedAccess, FILE_WRITE_DATA))
        return STATUS_ACCESS_DENIED;
    if (FlagOn(ReadAcquire(&DstFileNode->FilePolicy), FSP_FILE_POLICY_IMMUTABLE_DATA))
        return STATUS_MEDIA_WRITE_PROTECTED;

    PVOID InputBuffer = Irp->AssociatedIrp.SystemBuffer;
    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    if (0 == InputBuffer || 0 != OutputBufferLength)
        return STATUS_INVALID_PARAMETER;

    HANDLE SrcHandle = 0;
    LONGLONG SourceOffset = 0, TargetOffset = 0, ByteCount = 0;
    ULONG Flags = 0;

    if (IsEx)
    {
        if (InputBufferLength < sizeof(DUPLICATE_EXTENTS_DATA_EX))
            return STATUS_INVALID_BUFFER_SIZE;
        PDUPLICATE_EXTENTS_DATA_EX ExData = (PDUPLICATE_EXTENTS_DATA_EX)InputBuffer;
        if (sizeof(DUPLICATE_EXTENTS_DATA_EX) != ExData->Size)
            return STATUS_INVALID_PARAMETER;
        SrcHandle = ExData->FileHandle;
        SourceOffset = ExData->SourceFileOffset.QuadPart;
        TargetOffset = ExData->TargetFileOffset.QuadPart;
        ByteCount = ExData->ByteCount.QuadPart;
        Flags = ExData->Flags;
    }
    else
    {
        if (InputBufferLength < sizeof(DUPLICATE_EXTENTS_DATA))
            return STATUS_INVALID_BUFFER_SIZE;
        PDUPLICATE_EXTENTS_DATA Data = (PDUPLICATE_EXTENTS_DATA)InputBuffer;
        SrcHandle = Data->FileHandle;
        SourceOffset = Data->SourceFileOffset.QuadPart;
        TargetOffset = Data->TargetFileOffset.QuadPart;
        ByteCount = Data->ByteCount.QuadPart;
    }

    if (0 == SrcHandle ||
        SourceOffset < 0 || TargetOffset < 0 || ByteCount < 0 ||
        SourceOffset > MAXLONGLONG - ByteCount ||
        TargetOffset > MAXLONGLONG - ByteCount)
        return STATUS_INVALID_PARAMETER;

    PFILE_OBJECT SrcFileObject = 0;
    NTSTATUS Result = ObReferenceObjectByHandle(
        SrcHandle,
        FILE_READ_DATA,
        *IoFileObjectType,
        Irp->RequestorMode,
        (PVOID *)&SrcFileObject,
        0);
    if (!NT_SUCCESS(Result))
        return Result;

    /* 严格校验源句柄同卷所有权：DeviceObject + 有效 FSP_FILE_NODE + FsvolDeviceObject 一致 */
    if (IoGetRelatedDeviceObject(SrcFileObject) != IoGetRelatedDeviceObject(DstFileObject) ||
        !FspFileNodeIsValid(SrcFileObject->FsContext))
    {
        ObDereferenceObject(SrcFileObject);
        return STATUS_NOT_SAME_DEVICE;
    }

    FSP_FILE_NODE *SrcFileNode = SrcFileObject->FsContext;
    FSP_FILE_DESC *SrcFileDesc = SrcFileObject->FsContext2;
    if (SrcFileNode->FsvolDeviceObject != FsvolDeviceObject ||
        0 == SrcFileDesc ||
        SrcFileDesc->FileNode != SrcFileNode)
    {
        ObDereferenceObject(SrcFileObject);
        return STATUS_NOT_SAME_DEVICE;
    }

    if (SrcFileNode->IsDirectory || 0 != SrcFileNode->MainFileNode)
    {
        ObDereferenceObject(SrcFileObject);
        return STATUS_INVALID_PARAMETER;
    }

    /* 按严格指针序获取双节点排他 Full 锁，彻底杜绝并发双向克隆死锁 */
    BOOLEAN SameNode = (SrcFileNode == DstFileNode);
    FSP_FILE_NODE *FirstNode = SameNode ? DstFileNode :
        ((UINT_PTR)SrcFileNode < (UINT_PTR)DstFileNode ? SrcFileNode : DstFileNode);
    FSP_FILE_NODE *SecondNode = SameNode ? 0 :
        ((UINT_PTR)SrcFileNode < (UINT_PTR)DstFileNode ? DstFileNode : SrcFileNode);

    FspFsctlAcquireNodeFullRaw(FirstNode);
    if (0 != SecondNode)
        FspFsctlAcquireNodeFullRaw(SecondNode);

    /* 在源/目标均受排他锁保护下先刷源脏页并刷逐目标覆盖区间，并同步失效源/目标双端 Passthrough 映射（防 COW 绕过） */
    FspPassthroughInvalidateFileNode(SrcFileNode);
    if (!SameNode)
        FspPassthroughInvalidateFileNode(DstFileNode);
    PIRP SavedTopLevelIrp = IoGetTopLevelIrp();
    IoSetTopLevelIrp(0);
    Result = FspFsctlFlushRangeChunks(SrcFileNode, (UINT64)SourceOffset, (UINT64)ByteCount, FALSE);
    if (NT_SUCCESS(Result))
        Result = FspFsctlFlushRangeChunks(DstFileNode, (UINT64)TargetOffset, (UINT64)ByteCount, TRUE);
    IoSetTopLevelIrp(SavedTopLevelIrp);
    if (!NT_SUCCESS(Result))
    {
        if (0 != SecondNode)
            FspFsctlReleaseNodeFullRaw(SecondNode);
        FspFsctlReleaseNodeFullRaw(FirstNode);
        ObDereferenceObject(SrcFileObject);
        return Result;
    }

    FSP_FSCTL_TRANSACT_REQ *Request = 0;
    Result = FspIopCreateRequestEx(Irp, 0, sizeof(FSP_FSCTL_DUPLICATE_EXTENTS_REQ),
        FspFsvolFileSystemControlRequestFini, &Request);
    if (!NT_SUCCESS(Result))
    {
        if (0 != SecondNode)
            FspFsctlReleaseNodeFullRaw(SecondNode);
        FspFsctlReleaseNodeFullRaw(FirstNode);
        ObDereferenceObject(SrcFileObject);
        return Result;
    }

    FSP_FSCTL_DUPLICATE_EXTENTS_REQ *Payload = (FSP_FSCTL_DUPLICATE_EXTENTS_REQ *)Request->Buffer;
    RtlZeroMemory(Payload, sizeof(*Payload));
    Payload->SrcUserContext = SrcFileNode->UserContext;
    Payload->SrcUserContext2 = SrcFileDesc->UserContext2;
    Payload->SourceFileOffset = (UINT64)SourceOffset;
    Payload->TargetFileOffset = (UINT64)TargetOffset;
    Payload->ByteCount = (UINT64)ByteCount;
    Payload->Flags = Flags;

    Request->Kind = FspFsctlTransactFileSystemControlKind;
    Request->Req.FileSystemControl.UserContext = DstFileNode->UserContext;
    Request->Req.FileSystemControl.UserContext2 = DstFileDesc->UserContext2;
    Request->Req.FileSystemControl.FsControlCode = IrpSp->Parameters.FileSystemControl.FsControlCode;
    Request->Req.FileSystemControl.Buffer.Offset = 0;
    Request->Req.FileSystemControl.Buffer.Size = sizeof(FSP_FSCTL_DUPLICATE_EXTENTS_REQ);

    FspFsctlSetNodeFullOwnerRaw(FirstNode, Request);
    if (0 != SecondNode)
        FspFsctlSetNodeFullOwnerRaw(SecondNode, Request);

    FspIopRequestContext(Request, RequestFileNode) = FirstNode;
    FspIopRequestContext(Request, RequestSrcFileNode) = SecondNode;
    FspIopRequestContext(Request, RequestSrcFileObject) = SrcFileObject;
    FspIopRequestContext(Request, RequestLockMode) = (PVOID)(UINT_PTR)1;

    InterlockedIncrement64(&FsvolDeviceExtension->DiagFsctlForwarded);
    return FSP_STATUS_IOQ_POST;
}

static NTSTATUS FspFsvolFileSystemControlDuplicateExtentsComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response)
{
    PAGED_CODE();

    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT DstFileObject = IrpSp->FileObject;
    FSP_FILE_NODE *DstFileNode = DstFileObject->FsContext;
    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);
    const FSP_FSCTL_DUPLICATE_EXTENTS_REQ *Payload =
        (const FSP_FSCTL_DUPLICATE_EXTENTS_REQ *)Request->Buffer;
    UINT64 TargetOffset = Payload->TargetFileOffset;
    UINT64 ByteCount = Payload->ByteCount;

    FspPassthroughInvalidateFileNode(DstFileNode);

    if (sizeof(FSP_FSCTL_FILE_INFO) == Response->Rsp.FileSystemControl.Buffer.Size &&
        Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset + sizeof(FSP_FSCTL_FILE_INFO) <=
            (PUINT8)Response + Response->Size)
    {
        const FSP_FSCTL_FILE_INFO *FileInfo =
            (const FSP_FSCTL_FILE_INFO *)(Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset);
        FspFileNodeSetFileInfo(DstFileNode, DstFileObject, FileInfo, TRUE);
    }
    else
    {
        FspFileNodeInvalidateFileInfo(DstFileNode);
    }

    if (!FlagOn(DstFileObject->Flags, FO_FILE_MODIFIED))
        InterlockedOr((volatile LONG *)&DstFileObject->Flags, FO_FILE_MODIFIED);

    /* 先在持双节点排他 Full 锁期间同步失效源/目标双端 Passthrough 映射，再释放锁 */
    FSP_FILE_NODE *FirstNode = FspIopRequestContext(Request, RequestFileNode);
    FSP_FILE_NODE *SecondNode = FspIopRequestContext(Request, RequestSrcFileNode);
    if (0 != FirstNode)
        FspPassthroughInvalidateFileNode(FirstNode);
    if (0 != SecondNode)
        FspPassthroughInvalidateFileNode(SecondNode);
    FspIopRequestContext(Request, RequestFileNode) = 0;
    FspIopRequestContext(Request, RequestSrcFileNode) = 0;
    if (0 != SecondNode)
        FspFsctlReleaseNodeFullOwnerRaw(SecondNode, Request);
    if (0 != FirstNode)
        FspFsctlReleaseNodeFullOwnerRaw(FirstNode, Request);

    if (0 != DstFileNode->NonPaged->SectionObjectPointers.DataSectionObject ||
        0 != DstFileNode->NonPaged->SectionObjectPointers.SharedCacheMap)
    {
        FspFileNodeAcquireExclusive(DstFileNode, Full);
        PIRP SavedTopLevelIrp = IoGetTopLevelIrp();
        IoSetTopLevelIrp(0);
        (VOID)FspFsctlFlushRangeChunks(DstFileNode, TargetOffset, ByteCount, TRUE);
        IoSetTopLevelIrp(SavedTopLevelIrp);
        FspFileNodeRelease(DstFileNode, Full);
    }

    Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS FspFsvolFileSystemControlSetSparse(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!FsvolDeviceExtension->VolumeParams.SupportsExtentAndSparseFsctl)
        return STATUS_INVALID_DEVICE_REQUEST;

    PFILE_OBJECT FileObject = IrpSp->FileObject;
    if (!FspFileNodeIsValid(FileObject->FsContext))
        return STATUS_INVALID_PARAMETER;

    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    FSP_FILE_DESC *FileDesc = FileObject->FsContext2;
    ASSERT(FileNode == FileDesc->FileNode);

    if (FileNode->IsDirectory)
        return STATUS_INVALID_PARAMETER;
    if (!FlagOn(FileDesc->GrantedAccess, FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES))
        return STATUS_ACCESS_DENIED;
    if (FlagOn(ReadAcquire(&FileNode->FilePolicy), FSP_FILE_POLICY_IMMUTABLE_DATA))
        return STATUS_MEDIA_WRITE_PROTECTED;

    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    if (0 != OutputBufferLength)
        return STATUS_INVALID_PARAMETER;

    BOOLEAN SetSparse = TRUE;
    if (0 != InputBufferLength)
    {
        if (0 == Irp->AssociatedIrp.SystemBuffer || InputBufferLength < sizeof(FILE_SET_SPARSE_BUFFER))
            return STATUS_INVALID_BUFFER_SIZE;
        SetSparse = !!((PFILE_SET_SPARSE_BUFFER)Irp->AssociatedIrp.SystemBuffer)->SetSparse;
    }

    FspFileNodeAcquireExclusive(FileNode, Full);

    FSP_FSCTL_TRANSACT_REQ *Request = 0;
    NTSTATUS Result = FspIopCreateRequestEx(Irp, 0, sizeof(FSP_FSCTL_SET_SPARSE_REQ),
        FspFsvolFileSystemControlRequestFini, &Request);
    if (!NT_SUCCESS(Result))
    {
        FspFileNodeRelease(FileNode, Full);
        return Result;
    }

    FSP_FSCTL_SET_SPARSE_REQ *Payload = (FSP_FSCTL_SET_SPARSE_REQ *)Request->Buffer;
    Payload->SetSparse = SetSparse ? 1U : 0U;
    Payload->Reserved0 = 0;

    Request->Kind = FspFsctlTransactFileSystemControlKind;
    Request->Req.FileSystemControl.UserContext = FileNode->UserContext;
    Request->Req.FileSystemControl.UserContext2 = FileDesc->UserContext2;
    Request->Req.FileSystemControl.FsControlCode = FSCTL_SET_SPARSE;
    Request->Req.FileSystemControl.Buffer.Offset = 0;
    Request->Req.FileSystemControl.Buffer.Size = sizeof(FSP_FSCTL_SET_SPARSE_REQ);

    FspFileNodeSetOwner(FileNode, Full, Request);
    FspIopRequestContext(Request, RequestFileNode) = FileNode;

    InterlockedIncrement64(&FsvolDeviceExtension->DiagFsctlForwarded);
    return FSP_STATUS_IOQ_POST;
}

static NTSTATUS FspFsvolFileSystemControlSetSparseComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response)
{
    PAGED_CODE();

    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    FSP_FILE_NODE *FileNode = FileObject->FsContext;

    if (sizeof(FSP_FSCTL_FILE_INFO) == Response->Rsp.FileSystemControl.Buffer.Size &&
        Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset + sizeof(FSP_FSCTL_FILE_INFO) <=
            (PUINT8)Response + Response->Size)
    {
        const FSP_FSCTL_FILE_INFO *FileInfo =
            (const FSP_FSCTL_FILE_INFO *)(Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset);
        FspFileNodeSetFileInfo(FileNode, FileObject, FileInfo, FALSE);
    }
    else
    {
        FspFileNodeInvalidateFileInfo(FileNode);
    }

    FspFileNodeNotifyChange(FileNode, FILE_NOTIFY_CHANGE_ATTRIBUTES, FILE_ACTION_MODIFIED, FALSE);
    Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS FspFsvolFileSystemControlSetZeroData(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!FsvolDeviceExtension->VolumeParams.SupportsExtentAndSparseFsctl)
        return STATUS_INVALID_DEVICE_REQUEST;

    PFILE_OBJECT FileObject = IrpSp->FileObject;
    if (!FspFileNodeIsValid(FileObject->FsContext))
        return STATUS_INVALID_PARAMETER;

    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    FSP_FILE_DESC *FileDesc = FileObject->FsContext2;
    ASSERT(FileNode == FileDesc->FileNode);

    if (FileNode->IsDirectory)
        return STATUS_INVALID_PARAMETER;
    if (!FlagOn(FileDesc->GrantedAccess, FILE_WRITE_DATA))
        return STATUS_ACCESS_DENIED;
    if (FlagOn(ReadAcquire(&FileNode->FilePolicy), FSP_FILE_POLICY_IMMUTABLE_DATA))
        return STATUS_MEDIA_WRITE_PROTECTED;

    PVOID InputBuffer = Irp->AssociatedIrp.SystemBuffer;
    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    if (0 == InputBuffer || InputBufferLength < sizeof(FILE_ZERO_DATA_INFORMATION) || 0 != OutputBufferLength)
        return STATUS_INVALID_PARAMETER;

    PFILE_ZERO_DATA_INFORMATION ZeroInfo = (PFILE_ZERO_DATA_INFORMATION)InputBuffer;
    if (ZeroInfo->FileOffset.QuadPart < 0 ||
        ZeroInfo->BeyondFinalZero.QuadPart < ZeroInfo->FileOffset.QuadPart)
        return STATUS_INVALID_PARAMETER;

    UINT64 ZeroLen = (UINT64)(ZeroInfo->BeyondFinalZero.QuadPart - ZeroInfo->FileOffset.QuadPart);

    FspFileNodeAcquireExclusive(FileNode, Full);

    /* 打洞/清零必然使物理 Extent 映射陈旧：在排他锁下同步失效 Passthrough 映射 */
    FspPassthroughInvalidateFileNode(FileNode);

    NTSTATUS Result = FspFsctlFlushRangeChunks(FileNode, (UINT64)ZeroInfo->FileOffset.QuadPart, ZeroLen, TRUE);
    if (!NT_SUCCESS(Result))
    {
        FspFileNodeRelease(FileNode, Full);
        return Result;
    }

    FSP_FSCTL_TRANSACT_REQ *Request = 0;
    Result = FspIopCreateRequestEx(Irp, 0, sizeof(FSP_FSCTL_SET_ZERO_DATA_REQ),
        FspFsvolFileSystemControlRequestFini, &Request);
    if (!NT_SUCCESS(Result))
    {
        FspFileNodeRelease(FileNode, Full);
        return Result;
    }

    FSP_FSCTL_SET_ZERO_DATA_REQ *Payload = (FSP_FSCTL_SET_ZERO_DATA_REQ *)Request->Buffer;
    Payload->FileOffset = (UINT64)ZeroInfo->FileOffset.QuadPart;
    Payload->BeyondFinalZero = (UINT64)ZeroInfo->BeyondFinalZero.QuadPart;

    Request->Kind = FspFsctlTransactFileSystemControlKind;
    Request->Req.FileSystemControl.UserContext = FileNode->UserContext;
    Request->Req.FileSystemControl.UserContext2 = FileDesc->UserContext2;
    Request->Req.FileSystemControl.FsControlCode = FSCTL_SET_ZERO_DATA;
    Request->Req.FileSystemControl.Buffer.Offset = 0;
    Request->Req.FileSystemControl.Buffer.Size = sizeof(FSP_FSCTL_SET_ZERO_DATA_REQ);

    FspFileNodeSetOwner(FileNode, Full, Request);
    FspIopRequestContext(Request, RequestFileNode) = FileNode;

    InterlockedIncrement64(&FsvolDeviceExtension->DiagFsctlForwarded);
    return FSP_STATUS_IOQ_POST;
}

static NTSTATUS FspFsvolFileSystemControlSetZeroDataComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response)
{
    PAGED_CODE();

    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    FSP_FILE_NODE *FileNode = FileObject->FsContext;

    FspPassthroughInvalidateFileNode(FileNode);

    if (sizeof(FSP_FSCTL_FILE_INFO) == Response->Rsp.FileSystemControl.Buffer.Size &&
        Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset + sizeof(FSP_FSCTL_FILE_INFO) <=
            (PUINT8)Response + Response->Size)
    {
        const FSP_FSCTL_FILE_INFO *FileInfo =
            (const FSP_FSCTL_FILE_INFO *)(Response->Buffer + Response->Rsp.FileSystemControl.Buffer.Offset);
        FspFileNodeSetFileInfo(FileNode, FileObject, FileInfo, FALSE);
    }
    else
    {
        FspFileNodeInvalidateFileInfo(FileNode);
    }

    if (!FlagOn(FileObject->Flags, FO_FILE_MODIFIED))
        InterlockedOr((volatile LONG *)&FileObject->Flags, FO_FILE_MODIFIED);

    Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS FspFsvolFileSystemControlQueryAllocatedRanges(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *FsvolDeviceExtension = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!FsvolDeviceExtension->VolumeParams.SupportsExtentAndSparseFsctl)
        return STATUS_INVALID_DEVICE_REQUEST;

    PFILE_OBJECT FileObject = IrpSp->FileObject;
    if (!FspFileNodeIsValid(FileObject->FsContext))
        return STATUS_INVALID_PARAMETER;

    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    FSP_FILE_DESC *FileDesc = FileObject->FsContext2;
    ASSERT(FileNode == FileDesc->FileNode);

    if (FileNode->IsDirectory)
        return STATUS_INVALID_PARAMETER;

    PVOID InputBuffer = IrpSp->Parameters.FileSystemControl.Type3InputBuffer;
    ULONG InputBufferLength = IrpSp->Parameters.FileSystemControl.InputBufferLength;
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;

    if (0 == InputBuffer || InputBufferLength < sizeof(FILE_ALLOCATED_RANGE_BUFFER))
        return STATUS_INVALID_PARAMETER;

    FILE_ALLOCATED_RANGE_BUFFER QueryRange;
    if (UserMode == Irp->RequestorMode)
    {
        try
        {
            ProbeForRead(InputBuffer, sizeof(QueryRange), sizeof(UCHAR));
            RtlCopyMemory(&QueryRange, InputBuffer, sizeof(QueryRange));
        }
        except (EXCEPTION_EXECUTE_HANDLER)
        {
            return GetExceptionCode();
        }
    }
    else
    {
        RtlCopyMemory(&QueryRange, InputBuffer, sizeof(QueryRange));
    }

    if (QueryRange.FileOffset.QuadPart < 0 ||
        QueryRange.Length.QuadPart < 0 ||
        QueryRange.FileOffset.QuadPart > MAXLONGLONG - QueryRange.Length.QuadPart)
        return STATUS_INVALID_PARAMETER;

    if (0 < OutputBufferLength)
    {
        if (0 == Irp->UserBuffer && 0 == Irp->MdlAddress)
            return STATUS_INVALID_USER_BUFFER;
        if (OutputBufferLength < sizeof(FILE_ALLOCATED_RANGE_BUFFER))
            return STATUS_BUFFER_TOO_SMALL;
        /* METHOD_NEITHER 输出缓冲在客户端线程提前锁页，供异步完成线程安全拷贝 */
        NTSTATUS LockStatus = FspLockUserBuffer(Irp, OutputBufferLength, IoWriteAccess);
        if (!NT_SUCCESS(LockStatus))
            return LockStatus;
    }

    ULONG MaxOut = OutputBufferLength;
    if (MaxOut > FSP_FSCTL_TRANSACT_RSP_BUFFER_SIZEMAX)
        MaxOut = FSP_FSCTL_TRANSACT_RSP_BUFFER_SIZEMAX;
    MaxOut = (MaxOut / sizeof(FILE_ALLOCATED_RANGE_BUFFER)) * sizeof(FILE_ALLOCATED_RANGE_BUFFER);

    if (0 != FileObject->SectionObjectPointer->DataSectionObject ||
        0 != FileObject->SectionObjectPointer->SharedCacheMap)
    {
        /* 与 NTFS 语义一致：查询已分配区间前先刷脏页，确保尚未被 Lazy Writer 落盘的缓存写对用户态可见 */
        FspFileNodeAcquireExclusive(FileNode, Full);
        PIRP SavedTopLevelIrp = IoGetTopLevelIrp();
        IoSetTopLevelIrp(0);
        NTSTATUS FlushStatus = FspFsctlFlushRangeChunks(
            FileNode, (UINT64)QueryRange.FileOffset.QuadPart, (UINT64)QueryRange.Length.QuadPart, FALSE);
        IoSetTopLevelIrp(SavedTopLevelIrp);
        FspFileNodeRelease(FileNode, Full);
        if (!NT_SUCCESS(FlushStatus))
            return FlushStatus;
    }

    FspFileNodeAcquireShared(FileNode, Full);

    FSP_FSCTL_TRANSACT_REQ *Request = 0;
    NTSTATUS Result = FspIopCreateRequestEx(Irp, 0, sizeof(FSP_FSCTL_QUERY_ALLOCATED_RANGES_REQ),
        FspFsvolFileSystemControlRequestFini, &Request);
    if (!NT_SUCCESS(Result))
    {
        FspFileNodeRelease(FileNode, Full);
        return Result;
    }

    FSP_FSCTL_QUERY_ALLOCATED_RANGES_REQ *Payload =
        (FSP_FSCTL_QUERY_ALLOCATED_RANGES_REQ *)Request->Buffer;
    Payload->FileOffset = (UINT64)QueryRange.FileOffset.QuadPart;
    Payload->Length = (UINT64)QueryRange.Length.QuadPart;
    Payload->MaxOutputLength = MaxOut;
    Payload->Reserved0 = 0;

    Request->Kind = FspFsctlTransactFileSystemControlKind;
    Request->Req.FileSystemControl.UserContext = FileNode->UserContext;
    Request->Req.FileSystemControl.UserContext2 = FileDesc->UserContext2;
    Request->Req.FileSystemControl.FsControlCode = FSCTL_QUERY_ALLOCATED_RANGES;
    Request->Req.FileSystemControl.Buffer.Offset = 0;
    Request->Req.FileSystemControl.Buffer.Size = sizeof(FSP_FSCTL_QUERY_ALLOCATED_RANGES_REQ);

    FspFileNodeSetOwner(FileNode, Full, Request);
    FspIopRequestContext(Request, RequestFileNode) = FileNode;

    InterlockedIncrement64(&FsvolDeviceExtension->DiagFsctlForwarded);
    return FSP_STATUS_IOQ_POST;
}

static NTSTATUS FspFsvolFileSystemControlQueryAllocatedRangesComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response)
{
    PAGED_CODE();

    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG OutputBufferLength = IrpSp->Parameters.FileSystemControl.OutputBufferLength;
    ULONG RspOff = Response->Rsp.FileSystemControl.Buffer.Offset;
    ULONG RspSize = Response->Rsp.FileSystemControl.Buffer.Size;

    if (0 != (RspSize % sizeof(FILE_ALLOCATED_RANGE_BUFFER)) ||
        RspSize > OutputBufferLength ||
        Response->Buffer + RspOff + RspSize > (PUINT8)Response + Response->Size)
    {
        Irp->IoStatus.Information = 0;
        return STATUS_INTERNAL_ERROR;
    }

    if (0 < RspSize)
    {
        PVOID SystemAddress = (0 != Irp->MdlAddress) ?
            MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute) : 0;
        if (0 == SystemAddress)
        {
            Irp->IoStatus.Information = 0;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(SystemAddress, Response->Buffer + RspOff, RspSize);
    }

    Irp->IoStatus.Information = RspSize;
    return (STATUS_BUFFER_OVERFLOW == Response->IoStatus.Status) ?
        STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

static NTSTATUS FspFsvolFileSystemControl(
    PDEVICE_OBJECT FsvolDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    NTSTATUS Result = STATUS_INVALID_DEVICE_REQUEST;
    switch (IrpSp->MinorFunction)
    {
    case IRP_MN_USER_FS_REQUEST:
        switch (IrpSp->Parameters.FileSystemControl.FsControlCode)
        {
        case FSP_FSCTL_WORK:
        case FSP_FSCTL_WORK_BEST_EFFORT:
            Result = FspVolumeWork(FsvolDeviceObject, Irp, IrpSp);
            break;
        case FSP_FSCTL_QUERY_WINFSP:
        case FSCTL_IS_VOLUME_MOUNTED:
            Irp->IoStatus.Information = 0;
            Result = STATUS_SUCCESS;
            break;
        case FSCTL_GET_REPARSE_POINT:
            Result = FspFsvolFileSystemControlReparsePoint(FsvolDeviceObject, Irp, IrpSp, FALSE);
            break;
        case FSCTL_SET_REPARSE_POINT:
        case FSCTL_DELETE_REPARSE_POINT:
            Result = FspFsvolFileSystemControlReparsePoint(FsvolDeviceObject, Irp, IrpSp, TRUE);
            break;
        case FSCTL_DUPLICATE_EXTENTS_TO_FILE:
            Result = FspFsvolFileSystemControlDuplicateExtents(FsvolDeviceObject, Irp, IrpSp, FALSE);
            break;
        case FSCTL_DUPLICATE_EXTENTS_TO_FILE_EX:
            Result = FspFsvolFileSystemControlDuplicateExtents(FsvolDeviceObject, Irp, IrpSp, TRUE);
            break;
        case FSCTL_SET_SPARSE:
            Result = FspFsvolFileSystemControlSetSparse(FsvolDeviceObject, Irp, IrpSp);
            break;
        case FSCTL_SET_ZERO_DATA:
            Result = FspFsvolFileSystemControlSetZeroData(FsvolDeviceObject, Irp, IrpSp);
            break;
        case FSCTL_QUERY_ALLOCATED_RANGES:
            Result = FspFsvolFileSystemControlQueryAllocatedRanges(FsvolDeviceObject, Irp, IrpSp);
            break;
        case FSCTL_REQUEST_OPLOCK_LEVEL_1:
        case FSCTL_REQUEST_OPLOCK_LEVEL_2:
        case FSCTL_REQUEST_BATCH_OPLOCK:
        case FSCTL_OPLOCK_BREAK_ACKNOWLEDGE:
        case FSCTL_OPBATCH_ACK_CLOSE_PENDING:
        case FSCTL_OPLOCK_BREAK_NOTIFY:
        case FSCTL_OPLOCK_BREAK_ACK_NO_2:
        case FSCTL_REQUEST_FILTER_OPLOCK:
        case FSCTL_REQUEST_OPLOCK:
            Result = FspFsvolFileSystemControlOplock(FsvolDeviceObject, Irp, IrpSp);
            break;
        case FSCTL_QUERY_PERSISTENT_VOLUME_STATE:
            Result = FspFsvolFileSystemControlQueryPersistentVolumeState(FsvolDeviceObject, Irp, IrpSp);
            break;
        case FSCTL_FILESYSTEM_GET_STATISTICS:
            Result = FspFsvolFileSystemControlGetStatistics(FsvolDeviceObject, Irp, IrpSp);
            break;
        case FSCTL_GET_RETRIEVAL_POINTERS:
            Result = FspFsvolFileSystemControlGetRetrievalPointers(FsvolDeviceObject, Irp, IrpSp);
            break;
        }
        break;
    }

    return Result;
}

NTSTATUS FspFsvolFileSystemControlComplete(
    PIRP Irp, const FSP_FSCTL_TRANSACT_RSP *Response)
{
    FSP_ENTER_IOC(PAGED_CODE());

    /* exit now if we do not have a FileObject (FSP_FSCTL_WORK*) */
    if (0 == IrpSp->FileObject)
        FSP_RETURN();

    ULONG FsControlCode = (IRP_MN_USER_FS_REQUEST == IrpSp->MinorFunction) ?
        IrpSp->Parameters.FileSystemControl.FsControlCode : 0;

    if (!NT_SUCCESS(Response->IoStatus.Status) &&
        !(STATUS_BUFFER_OVERFLOW == Response->IoStatus.Status &&
          FSCTL_QUERY_ALLOCATED_RANGES == FsControlCode))
    {
        Irp->IoStatus.Information = 0;
        Result = Response->IoStatus.Status;
        FSP_RETURN();
    }

    PFILE_OBJECT FileObject = IrpSp->FileObject;
    FSP_FILE_NODE *FileNode = FileObject->FsContext;
    FSP_FSCTL_TRANSACT_REQ *Request = FspIrpRequest(Irp);

    Result = STATUS_INVALID_DEVICE_REQUEST;
    switch (IrpSp->MinorFunction)
    {
    case IRP_MN_USER_FS_REQUEST:
        switch (FsControlCode)
        {
        case FSCTL_GET_REPARSE_POINT:
            Result = FspFsvolFileSystemControlReparsePointComplete(Irp, Response, FALSE);
            break;
        case FSCTL_SET_REPARSE_POINT:
        case FSCTL_DELETE_REPARSE_POINT:
            Result = FspFsvolFileSystemControlReparsePointComplete(Irp, Response, TRUE);
            break;
        case FSCTL_DUPLICATE_EXTENTS_TO_FILE:
        case FSCTL_DUPLICATE_EXTENTS_TO_FILE_EX:
            Result = FspFsvolFileSystemControlDuplicateExtentsComplete(Irp, Response);
            break;
        case FSCTL_SET_SPARSE:
            Result = FspFsvolFileSystemControlSetSparseComplete(Irp, Response);
            break;
        case FSCTL_SET_ZERO_DATA:
            Result = FspFsvolFileSystemControlSetZeroDataComplete(Irp, Response);
            break;
        case FSCTL_QUERY_ALLOCATED_RANGES:
            Result = FspFsvolFileSystemControlQueryAllocatedRangesComplete(Irp, Response);
            break;
        }
        break;
    }

    ASSERT(STATUS_INVALID_DEVICE_REQUEST != Result);

    if (0 == FspIopRequestContext(Request, RequestLockMode))
    {
        FspIopRequestContext(Request, RequestFileNode) = 0;
        FspFileNodeReleaseOwner(FileNode, Full, Request);
    }
    /* RequestLockMode == 1 (DuplicateExtents) 交由 FspFsvolFileSystemControlRequestFini 统一逆序解锁并解引用 SrcFileObject */

    FSP_LEAVE_IOC(
        "%s%sFileObject=%p",
        IRP_MN_USER_FS_REQUEST == IrpSp->MinorFunction ?
            IoctlCodeSym(IrpSp->Parameters.FileSystemControl.FsControlCode) : "",
        IRP_MN_USER_FS_REQUEST == IrpSp->MinorFunction ? ", " : "",
        IrpSp->FileObject);
}

static VOID FspFsvolFileSystemControlRequestFini(FSP_FSCTL_TRANSACT_REQ *Request, PVOID Context[4])
{
    PAGED_CODE();

    FSP_FILE_NODE *FirstNode = Context[RequestFileNode];
    FSP_FILE_NODE *SecondNode = Context[RequestSrcFileNode];
    PFILE_OBJECT SrcFileObject = Context[RequestSrcFileObject];
    UINT_PTR LockMode = (UINT_PTR)Context[RequestLockMode];

    if (1 == LockMode)
    {
        if (0 != FirstNode)
            FspPassthroughInvalidateFileNode(FirstNode);
        if (0 != SecondNode)
            FspPassthroughInvalidateFileNode(SecondNode);
        if (0 != SecondNode)
            FspFsctlReleaseNodeFullOwnerRaw(SecondNode, Request);
        if (0 != FirstNode)
            FspFsctlReleaseNodeFullOwnerRaw(FirstNode, Request);
        if (0 != SrcFileObject)
            ObDereferenceObject(SrcFileObject);
    }
    else if (0 != FirstNode)
    {
        if (FSCTL_SET_ZERO_DATA == Request->Req.FileSystemControl.FsControlCode)
            FspPassthroughInvalidateFileNode(FirstNode);
        FspFileNodeReleaseOwner(FirstNode, Full, Request);
    }
}

NTSTATUS FspFileSystemControl(
    PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    FSP_ENTER_MJ(PAGED_CODE());

    switch (FspDeviceExtension(DeviceObject)->Kind)
    {
    case FspFsvolDeviceExtensionKind:
        FSP_RETURN(Result = FspFsvolFileSystemControl(DeviceObject, Irp, IrpSp));
    case FspFsctlDeviceExtensionKind:
        FSP_RETURN(Result = FspFsctlFileSystemControl(DeviceObject, Irp, IrpSp));
    default:
        FSP_RETURN(Result = STATUS_INVALID_DEVICE_REQUEST);
    }

    FSP_LEAVE_MJ(
        "%s%sFileObject=%p",
        IRP_MN_USER_FS_REQUEST == IrpSp->MinorFunction ?
            IoctlCodeSym(IrpSp->Parameters.FileSystemControl.FsControlCode) : "",
        IRP_MN_USER_FS_REQUEST == IrpSp->MinorFunction ? ", " : "",
        IrpSp->FileObject);
}
