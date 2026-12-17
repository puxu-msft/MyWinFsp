/**
 * @file sys/coverage.c
 *
 * [长期有效] WinFsp 内核运行期边覆盖率（FSP_COV_ENABLE）实现。
 * 本文件在构建时显式排除 /fsanitize-coverage 插桩，防止回调自递归。
 *
 * 安全与 HVCI / Driver Verifier (0x0200003B) 约束：
 * - 全部运行期数据结构分配自 NonPagedPoolNx；
 * - __sanitizer_cov_trace_pc_guard 零锁、零分配、零分页访问、支持任意 IRQL（含 DISPATCH_LEVEL）；
 * - 仅在 FSP_COV_ENABLE 定义时参与编译，默认 Release 构建 0 字节开销。
 */

#include <sys/driver.h>

#ifdef FSP_COV_ENABLE

#include <ntimage.h>
#include <intrin.h>

#pragma intrinsic(_ReturnAddress)

#define FSP_COV_POOL_TAG                'voCF'
#define FSP_COV_CV_SIGNATURE_RSDS       0x53445352U /* 'RSDS' */

/*
 * MSVC /fsanitize-coverage=trace-pc-guard 生成的链接器锚点符号：
 *   .sancov$A -> __sancov$TracePCGuardStart (8 B)
 *   .sancov$B -> 各函数 UINT32 Guard 数组
 *   .sancov$C -> __sancov$TracePCGuardEnd   (8 B)
 * 链接期通过 /MERGE:.sancov=.data 合入标准非分页 .data 节以 100% 满足 HVCI。
 */
extern UINT64 __sancov$TracePCGuardStart;
extern UINT64 __sancov$TracePCGuardEnd;
extern IMAGE_DOS_HEADER __ImageBase;

/* 被全部插桩目标文件引用的数据锚点 */
int _SancovPcGuardUsed = 0;

typedef struct _FSP_COV_CV_INFO_PDB70
{
    UINT32 CvSignature;
    UINT8  Signature[16];
    UINT32 Age;
} FSP_COV_CV_INFO_PDB70;

typedef struct _FSP_COV_STATE
{
    volatile LONG Active;
    volatile LONG InFlight;
    BOOLEAN Initialized;
    UINT32 Mode;
    UINT32 Flags;
    UINT32 TotalPoints;
    UINT32 BitmapWords;
    UINT32 BitmapBytes;
    ULONG_PTR ImageBase;
    UINT32 ImageSize;
    UINT32 ModuleTimeDateStamp;
    UINT32 PdbAge;
    UINT8  PdbGuid[16];
    UINT32 *GuardStart;
    UINT32 *GuardEnd;
    volatile LONG *Bitmap;
    volatile LONG *PcRvaTable;
} FSP_COV_STATE;

static FSP_COV_STATE FspCovState;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, FspCovInitialize)
#pragma alloc_text(PAGE, FspCovFinalize)
#pragma alloc_text(PAGE, FspCovDeviceControl)
#endif

static UINT32 FspCovPopcount32(UINT32 Value)
{
    Value = Value - ((Value >> 1) & 0x55555555U);
    Value = (Value & 0x33333333U) + ((Value >> 2) & 0x33333333U);
    return (((Value + (Value >> 4)) & 0x0F0F0F0FU) * 0x01010101U) >> 24;
}

static VOID FspCovExtractPeProvenance(VOID)
{
    const UCHAR *Base = (const UCHAR *)&__ImageBase;
    const IMAGE_DOS_HEADER *Dos = &(__ImageBase);

    FspCovState.ImageBase = (ULONG_PTR)Base;
    FspCovState.ImageSize = 0;
    FspCovState.ModuleTimeDateStamp = 0;
    FspCovState.PdbAge = 0;
    RtlZeroMemory(FspCovState.PdbGuid, sizeof(FspCovState.PdbGuid));

    if (IMAGE_DOS_SIGNATURE != Dos->e_magic)
        return;
    if (Dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER) || Dos->e_lfanew > 0x1000L)
        return;

    const IMAGE_NT_HEADERS *Nt = (const IMAGE_NT_HEADERS *)(Base + (ULONG)Dos->e_lfanew);
    if (IMAGE_NT_SIGNATURE != Nt->Signature)
        return;

    UINT32 ImageSize = Nt->OptionalHeader.SizeOfImage;
    if (ImageSize < (UINT32)Dos->e_lfanew + sizeof(IMAGE_NT_HEADERS))
        return;

    FspCovState.ImageSize = ImageSize;
    FspCovState.ModuleTimeDateStamp = Nt->FileHeader.TimeDateStamp;

    if (Nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG)
        return;

    IMAGE_DATA_DIRECTORY DebugData = Nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (0 == DebugData.VirtualAddress || DebugData.Size < sizeof(IMAGE_DEBUG_DIRECTORY))
        return;
    if (DebugData.VirtualAddress >= ImageSize || DebugData.Size > ImageSize - DebugData.VirtualAddress)
        return;

    UINT32 EntryCount = DebugData.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
    const IMAGE_DEBUG_DIRECTORY *Entries =
        (const IMAGE_DEBUG_DIRECTORY *)(Base + DebugData.VirtualAddress);

    for (UINT32 i = 0; i < EntryCount; i++)
    {
        if (IMAGE_DEBUG_TYPE_CODEVIEW != Entries[i].Type)
            continue;
        UINT32 Rva = Entries[i].AddressOfRawData;
        UINT32 Size = Entries[i].SizeOfData;
        if (0 == Rva || Size < sizeof(FSP_COV_CV_INFO_PDB70))
            continue;
        if (Rva >= ImageSize || Size > ImageSize - Rva)
            continue;

        const FSP_COV_CV_INFO_PDB70 *Cv = (const FSP_COV_CV_INFO_PDB70 *)(Base + Rva);
        if (FSP_COV_CV_SIGNATURE_RSDS != Cv->CvSignature)
            continue;

        RtlCopyMemory(FspCovState.PdbGuid, Cv->Signature, sizeof(FspCovState.PdbGuid));
        FspCovState.PdbAge = Cv->Age;
        FspCovState.Flags |= FSP_COV_INFO_FLAG_HAS_PDB_GUID;
        break;
    }
}

/*
 * 非分页运行期覆盖率回调（支持任意 IRQL，严禁放入 PAGE/INIT 节）。
 */
void __cdecl __sanitizer_cov_trace_pc_guard(UINT32 *Guard)
{
    if (0 == Guard)
        return;

    if (0 == ReadAcquire(&FspCovState.Active))
        return;

    UINT32 Id = *Guard;
    if (0 == Id)
        return;

    InterlockedIncrement(&FspCovState.InFlight);
    if (0 != ReadAcquire(&FspCovState.Active))
    {
        UINT32 Total = FspCovState.TotalPoints;
        if (Id <= Total)
        {
            UINT32 Index = Id - 1U;
            volatile LONG *WordPtr = &FspCovState.Bitmap[Index >> 5];
            LONG BitMask = (LONG)(1UL << (Index & 31U));

            if (0 == (ReadNoFence(WordPtr) & BitMask))
                InterlockedOr(WordPtr, BitMask);

            volatile LONG *PcPtr = &FspCovState.PcRvaTable[Index];
            if (0 == ReadNoFence(PcPtr))
            {
                ULONG_PTR RetAddr = (ULONG_PTR)_ReturnAddress();
                ULONG_PTR BaseAddr = FspCovState.ImageBase;
                if (RetAddr >= BaseAddr && (RetAddr - BaseAddr) < (ULONG_PTR)FspCovState.ImageSize)
                {
                    LONG Rva = (LONG)(UINT32)(RetAddr - BaseAddr);
                    if (0 != Rva)
                        InterlockedCompareExchange(PcPtr, Rva, 0);
                }
            }
        }
    }
    InterlockedDecrement(&FspCovState.InFlight);
}

VOID FspCovInitialize(VOID)
{
    RtlZeroMemory(&FspCovState, sizeof(FspCovState));
    FspCovState.Mode = FSP_COV_MODE_COMPILER_EDGE;
    FspCovState.Flags = FSP_COV_INFO_FLAG_HAS_PC_TABLE | FSP_COV_INFO_FLAG_SUPPORTS_RESET;

    FspCovExtractPeProvenance();

    ULONG_PTR StartAddr = (ULONG_PTR)&__sancov$TracePCGuardStart + sizeof(__sancov$TracePCGuardStart);
    ULONG_PTR EndAddr = (ULONG_PTR)&__sancov$TracePCGuardEnd;
    if (EndAddr <= StartAddr)
        return;

    SIZE_T SpanBytes = (SIZE_T)(EndAddr - StartAddr);
    SIZE_T PointCount = SpanBytes / sizeof(UINT32);
    if (0 == PointCount)
        return;
    if (PointCount > FSP_COV_MAX_POINTS)
        PointCount = FSP_COV_MAX_POINTS;

    UINT32 TotalPoints = (UINT32)PointCount;
    UINT32 BitmapWords = (TotalPoints + 31U) / 32U;
    UINT32 BitmapBytes = BitmapWords * (UINT32)sizeof(UINT32);
    SIZE_T PcTableBytes = (SIZE_T)TotalPoints * sizeof(UINT32);

    volatile LONG *Bitmap = (volatile LONG *)ExAllocatePoolWithTag(
        NonPagedPoolNx, BitmapBytes, FSP_COV_POOL_TAG);
    if (0 == Bitmap)
        return;
    RtlZeroMemory((PVOID)Bitmap, BitmapBytes);

    volatile LONG *PcRvaTable = (volatile LONG *)ExAllocatePoolWithTag(
        NonPagedPoolNx, PcTableBytes, FSP_COV_POOL_TAG);
    if (0 == PcRvaTable)
    {
        ExFreePoolWithTag((PVOID)Bitmap, FSP_COV_POOL_TAG);
        return;
    }
    RtlZeroMemory((PVOID)PcRvaTable, PcTableBytes);

    UINT32 *GuardStart = (UINT32 *)StartAddr;
    for (UINT32 i = 0; i < TotalPoints; i++)
        GuardStart[i] = i + 1U;

    FspCovState.TotalPoints = TotalPoints;
    FspCovState.BitmapWords = BitmapWords;
    FspCovState.BitmapBytes = BitmapBytes;
    FspCovState.GuardStart = GuardStart;
    FspCovState.GuardEnd = GuardStart + TotalPoints;
    FspCovState.Bitmap = Bitmap;
    FspCovState.PcRvaTable = PcRvaTable;
    FspCovState.Initialized = TRUE;

    InterlockedExchange(&FspCovState.Active, 1);
}

VOID FspCovFinalize(VOID)
{
    PAGED_CODE();

    if (!FspCovState.Initialized)
        return;

    InterlockedExchange(&FspCovState.Active, 0);
    while (0 != ReadAcquire(&FspCovState.InFlight))
        KeStallExecutionProcessor(1);

    if (0 != FspCovState.GuardStart)
    {
        for (UINT32 i = 0; i < FspCovState.TotalPoints; i++)
            FspCovState.GuardStart[i] = 0;
    }

    if (0 != FspCovState.PcRvaTable)
    {
        ExFreePoolWithTag((PVOID)FspCovState.PcRvaTable, FSP_COV_POOL_TAG);
        FspCovState.PcRvaTable = 0;
    }
    if (0 != FspCovState.Bitmap)
    {
        ExFreePoolWithTag((PVOID)FspCovState.Bitmap, FSP_COV_POOL_TAG);
        FspCovState.Bitmap = 0;
    }

    FspCovState.TotalPoints = 0;
    FspCovState.BitmapWords = 0;
    FspCovState.BitmapBytes = 0;
    FspCovState.GuardStart = 0;
    FspCovState.GuardEnd = 0;
    FspCovState.Initialized = FALSE;
}

NTSTATUS FspCovDeviceControl(
    PDEVICE_OBJECT FsctlDeviceObject, PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(FsctlDeviceObject);

    if (!FspCovState.Initialized || 0 == ReadAcquire(&FspCovState.Active))
        return STATUS_DEVICE_NOT_READY;

    ULONG IoControlCode = IrpSp->Parameters.DeviceIoControl.IoControlCode;
    ULONG InputLength = IrpSp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG OutputLength = IrpSp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID SystemBuffer = Irp->AssociatedIrp.SystemBuffer;

    switch (IoControlCode)
    {
    case FSP_IOCTL_COV_QUERY_INFO:
        {
            if (OutputLength < sizeof(FSP_COV_INFO) || 0 == SystemBuffer)
                return STATUS_BUFFER_TOO_SMALL;

            FSP_COV_INFO Info;
            RtlZeroMemory(&Info, sizeof(Info));
            Info.Magic = FSP_COV_MAGIC;
            Info.ProtocolVersion = FSP_COV_PROTOCOL_VERSION;
            Info.Mode = FspCovState.Mode;
            Info.Flags = FspCovState.Flags;
            Info.ImageBaseRva = 0;
            Info.ImageSize = FspCovState.ImageSize;
            Info.TotalPoints = FspCovState.TotalPoints;
            Info.BitmapBytes = FspCovState.BitmapBytes;
            Info.ModuleTimeDateStamp = FspCovState.ModuleTimeDateStamp;
            Info.PdbAge = FspCovState.PdbAge;
            RtlCopyMemory(Info.PdbGuid, FspCovState.PdbGuid, sizeof(Info.PdbGuid));

            UINT64 HitCount = 0;
            for (UINT32 w = 0; w < FspCovState.BitmapWords; w++)
            {
                UINT32 Word = (UINT32)ReadNoFence(&FspCovState.Bitmap[w]);
                if (0 != Word)
                    HitCount += FspCovPopcount32(Word);
            }
            Info.HitPointsSnapshot = HitCount;

            RtlCopyMemory(SystemBuffer, &Info, sizeof(Info));
            Irp->IoStatus.Information = sizeof(FSP_COV_INFO);
            return STATUS_SUCCESS;
        }

    case FSP_IOCTL_COV_SNAPSHOT:
        {
            FSP_COV_SNAPSHOT_IN In;
            RtlZeroMemory(&In, sizeof(In));
            if (0 != InputLength)
            {
                if (InputLength < sizeof(FSP_COV_SNAPSHOT_IN) || 0 == SystemBuffer)
                    return STATUS_INVALID_PARAMETER;
                RtlCopyMemory(&In, SystemBuffer, sizeof(In));
                if (0 != (In.Flags & ~FSP_COV_SNAPSHOT_VALID_FLAGS) ||
                    0 != In.Reserved ||
                    0 != (In.ByteOffset & 3U))
                    return STATUS_INVALID_PARAMETER;
            }

            if (OutputLength < sizeof(FSP_COV_SNAPSHOT_OUT_HEADER) || 0 == SystemBuffer)
                return STATUS_BUFFER_TOO_SMALL;

            if (In.ByteOffset > FspCovState.BitmapBytes)
                return STATUS_INVALID_PARAMETER;

            ULONG AvailBytes = FspCovState.BitmapBytes - In.ByteOffset;
            ULONG CapBytes = (OutputLength - (ULONG)sizeof(FSP_COV_SNAPSHOT_OUT_HEADER)) & ~3UL;
            ULONG CopyBytes = AvailBytes < CapBytes ? AvailBytes : CapBytes;
            ULONG StartWord = In.ByteOffset >> 2;
            ULONG WordCount = CopyBytes >> 2;
            BOOLEAN DoReset = (0 != (In.Flags & FSP_COV_SNAPSHOT_FLAG_RESET));

            UINT32 *OutWords = (UINT32 *)((PUCHAR)SystemBuffer + sizeof(FSP_COV_SNAPSHOT_OUT_HEADER));
            UINT32 HitChunk = 0;
            for (ULONG i = 0; i < WordCount; i++)
            {
                UINT32 Word = DoReset
                    ? (UINT32)InterlockedExchange(&FspCovState.Bitmap[StartWord + i], 0)
                    : (UINT32)ReadNoFence(&FspCovState.Bitmap[StartWord + i]);
                OutWords[i] = Word;
                if (0 != Word)
                    HitChunk += FspCovPopcount32(Word);
            }

            FSP_COV_SNAPSHOT_OUT_HEADER Header;
            RtlZeroMemory(&Header, sizeof(Header));
            Header.Magic = FSP_COV_MAGIC;
            Header.ProtocolVersion = FSP_COV_PROTOCOL_VERSION;
            Header.TotalPoints = FspCovState.TotalPoints;
            Header.TotalBitmapBytes = FspCovState.BitmapBytes;
            Header.ByteOffset = In.ByteOffset;
            Header.CopiedBytes = CopyBytes;
            Header.HitPointsInChunk = HitChunk;
            Header.FlagsApplied = DoReset ? FSP_COV_SNAPSHOT_FLAG_RESET : FSP_COV_SNAPSHOT_FLAG_NONE;

            RtlCopyMemory(SystemBuffer, &Header, sizeof(Header));
            Irp->IoStatus.Information = sizeof(FSP_COV_SNAPSHOT_OUT_HEADER) + CopyBytes;
            return STATUS_SUCCESS;
        }

    case FSP_IOCTL_COV_GET_PC_TABLE:
        {
            FSP_COV_PC_TABLE_IN In;
            RtlZeroMemory(&In, sizeof(In));
            if (0 != InputLength)
            {
                if (InputLength < sizeof(FSP_COV_PC_TABLE_IN) || 0 == SystemBuffer)
                    return STATUS_INVALID_PARAMETER;
                RtlCopyMemory(&In, SystemBuffer, sizeof(In));
                if (0 != In.Reserved)
                    return STATUS_INVALID_PARAMETER;
            }

            if (OutputLength < sizeof(FSP_COV_PC_TABLE_OUT_HEADER) || 0 == SystemBuffer)
                return STATUS_BUFFER_TOO_SMALL;

            if (In.StartIndex > FspCovState.TotalPoints)
                return STATUS_INVALID_PARAMETER;

            ULONG AvailEntries = FspCovState.TotalPoints - In.StartIndex;
            ULONG CapEntries = (OutputLength - (ULONG)sizeof(FSP_COV_PC_TABLE_OUT_HEADER)) / (ULONG)sizeof(UINT32);
            if (0 != In.MaxEntries && In.MaxEntries < CapEntries)
                CapEntries = In.MaxEntries;
            ULONG Count = AvailEntries < CapEntries ? AvailEntries : CapEntries;

            UINT32 *OutEntries = (UINT32 *)((PUCHAR)SystemBuffer + sizeof(FSP_COV_PC_TABLE_OUT_HEADER));
            for (ULONG i = 0; i < Count; i++)
                OutEntries[i] = (UINT32)ReadNoFence(&FspCovState.PcRvaTable[In.StartIndex + i]);

            FSP_COV_PC_TABLE_OUT_HEADER Header;
            RtlZeroMemory(&Header, sizeof(Header));
            Header.Magic = FSP_COV_MAGIC;
            Header.ProtocolVersion = FSP_COV_PROTOCOL_VERSION;
            Header.TotalPoints = FspCovState.TotalPoints;
            Header.StartIndex = In.StartIndex;
            Header.EntryCount = Count;
            Header.Reserved = 0;

            RtlCopyMemory(SystemBuffer, &Header, sizeof(Header));
            Irp->IoStatus.Information = sizeof(FSP_COV_PC_TABLE_OUT_HEADER) + Count * sizeof(UINT32);
            return STATUS_SUCCESS;
        }

    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

#endif /* FSP_COV_ENABLE */
