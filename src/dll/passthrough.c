/**
 * @file dll/passthrough.c
 *
 * [长期有效] FSP-Passthrough v1 用户态 C 控制面 API 封装。
 * 遵循 WinFsp DLL 零 CRT 规范（仅使用 MemAlloc/MemFree 与 Win32 API，单函数栈 < 4 KiB）。
 */

#include <dll/library.h>

static NTSTATUS FspPassthroughDeviceIoControlSync(
    HANDLE VolumeHandle,
    DWORD ControlCode,
    PVOID InBuf,
    DWORD InLen,
    PVOID OutBuf,
    DWORD OutLen,
    DWORD *PBytes)
{
    if (0 == VolumeHandle || INVALID_HANDLE_VALUE == VolumeHandle)
        return STATUS_INVALID_HANDLE;

    HANDLE Evt = CreateEventW(0, TRUE, FALSE, 0);
    if (0 == Evt)
        return FspNtStatusFromWin32(GetLastError());

    OVERLAPPED Ov;
    memset(&Ov, 0, sizeof(Ov));
    Ov.hEvent = Evt;

    DWORD Bytes = 0;
    BOOL Ok = DeviceIoControl(
        VolumeHandle,
        ControlCode,
        InBuf, InLen,
        OutBuf, OutLen,
        &Bytes,
        &Ov);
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

FSP_API NTSTATUS FspPassthroughQueryCaps(
    HANDLE VolumeHandle,
    FSP_PASSTHROUGH_CAPS *Caps)
{
    if (0 == Caps)
        return STATUS_INVALID_PARAMETER;

    memset(Caps, 0, sizeof(*Caps));
    DWORD Bytes = 0;
    NTSTATUS Status = FspPassthroughDeviceIoControlSync(
        VolumeHandle,
        FSP_IOCTL_PASSTHROUGH_QUERY_CAPS,
        0, 0,
        Caps, (DWORD)sizeof(*Caps),
        &Bytes);
    if (!NT_SUCCESS(Status))
        return Status;
    if (Bytes < sizeof(*Caps) || FSP_PASSTHROUGH_MAGIC != Caps->Magic)
        return STATUS_INVALID_DEVICE_STATE;
    return STATUS_SUCCESS;
}

FSP_API NTSTATUS FspPassthroughRegisterBacking(
    HANDLE VolumeHandle,
    HANDLE BackingHandle,
    UINT32 AccessFlags,
    FSP_PASSTHROUGH_REGISTER_BACKING_OUT *Out)
{
    if (0 == BackingHandle || INVALID_HANDLE_VALUE == BackingHandle || 0 == Out)
        return STATUS_INVALID_PARAMETER;

    FSP_PASSTHROUGH_REGISTER_BACKING_IN In;
    memset(&In, 0, sizeof(In));
    In.BackingHandle = (UINT64)(UINT_PTR)BackingHandle;
    In.AccessFlags = AccessFlags;

    memset(Out, 0, sizeof(*Out));
    DWORD Bytes = 0;
    NTSTATUS Status = FspPassthroughDeviceIoControlSync(
        VolumeHandle,
        FSP_IOCTL_PASSTHROUGH_REGISTER_BACKING,
        &In, (DWORD)sizeof(In),
        Out, (DWORD)sizeof(*Out),
        &Bytes);
    if (!NT_SUCCESS(Status))
        return Status;
    if (Bytes < sizeof(*Out) || FSP_PASSTHROUGH_BACKING_ID_INVALID == Out->BackingId)
        return STATUS_INVALID_DEVICE_STATE;
    return STATUS_SUCCESS;
}

FSP_API NTSTATUS FspPassthroughUnregisterBacking(
    HANDLE VolumeHandle,
    UINT32 BackingId)
{
    if (FSP_PASSTHROUGH_BACKING_ID_INVALID == BackingId)
        return STATUS_INVALID_PARAMETER;

    FSP_PASSTHROUGH_UNREGISTER_BACKING_IN In;
    memset(&In, 0, sizeof(In));
    In.BackingId = BackingId;

    return FspPassthroughDeviceIoControlSync(
        VolumeHandle,
        FSP_IOCTL_PASSTHROUGH_UNREGISTER_BACKING,
        &In, (DWORD)sizeof(In),
        0, 0,
        0);
}

FSP_API NTSTATUS FspPassthroughSetExtents(
    HANDLE VolumeHandle,
    UINT64 UserContext,
    UINT32 Flags,
    const FSP_PASSTHROUGH_EXTENT *Extents,
    UINT32 ExtentCount)
{
    if (ExtentCount > FSP_PASSTHROUGH_MAX_EXTENTS_PER_FILE)
        return STATUS_INVALID_PARAMETER;
    if (0 != ExtentCount && 0 == Extents)
        return STATUS_INVALID_PARAMETER;

    SIZE_T ExtentsBytes = (SIZE_T)ExtentCount * sizeof(FSP_PASSTHROUGH_EXTENT);
    SIZE_T TotalSize = sizeof(FSP_PASSTHROUGH_SET_EXTENTS_IN) + ExtentsBytes;
    if (TotalSize > 0x7FFFFFFFU)
        return STATUS_INVALID_PARAMETER;

    PUINT8 Buf = (PUINT8)MemAlloc(TotalSize);
    if (0 == Buf)
        return STATUS_INSUFFICIENT_RESOURCES;

    FSP_PASSTHROUGH_SET_EXTENTS_IN *Header = (FSP_PASSTHROUGH_SET_EXTENTS_IN *)Buf;
    memset(Header, 0, sizeof(*Header));
    Header->UserContext = UserContext;
    Header->Flags = Flags;
    Header->ExtentCount = ExtentCount;

    if (0 != ExtentCount)
        memcpy(Buf + sizeof(*Header), Extents, ExtentsBytes);

    NTSTATUS Status = FspPassthroughDeviceIoControlSync(
        VolumeHandle,
        FSP_IOCTL_PASSTHROUGH_SET_EXTENTS,
        Buf, (DWORD)TotalSize,
        0, 0,
        0);

    MemFree(Buf);
    return Status;
}

FSP_API NTSTATUS FspPassthroughClearExtents(
    HANDLE VolumeHandle,
    UINT64 UserContext,
    UINT32 Flags)
{
    FSP_PASSTHROUGH_CLEAR_EXTENTS_IN In;
    memset(&In, 0, sizeof(In));
    In.UserContext = UserContext;
    In.Flags = Flags;

    return FspPassthroughDeviceIoControlSync(
        VolumeHandle,
        FSP_IOCTL_PASSTHROUGH_CLEAR_EXTENTS,
        &In, (DWORD)sizeof(In),
        0, 0,
        0);
}

FSP_API NTSTATUS FspPassthroughGetStats(
    HANDLE VolumeHandle,
    FSP_PASSTHROUGH_STATS *Stats)
{
    if (0 == Stats)
        return STATUS_INVALID_PARAMETER;

    memset(Stats, 0, sizeof(*Stats));
    DWORD Bytes = 0;
    NTSTATUS Status = FspPassthroughDeviceIoControlSync(
        VolumeHandle,
        FSP_IOCTL_PASSTHROUGH_GET_STATS,
        0, 0,
        Stats, (DWORD)sizeof(*Stats),
        &Bytes);
    if (!NT_SUCCESS(Status))
        return Status;
    if (Bytes < sizeof(*Stats))
        return STATUS_INVALID_DEVICE_STATE;
    return STATUS_SUCCESS;
}
