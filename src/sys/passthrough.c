/**
 * @file sys/passthrough.c
 *
 * [长期有效] FSP-Passthrough v1 实验性内核数据直通 / Extent Map 引擎实现。
 *
 * 设计与安全不变式：
 *   - PT-01（绝对防自环）: REGISTER_BACKING 经调用者 RequestorMode + IoFileObjectType 校验句柄权限，
 *     并强制拒绝任何指向本驱动（FspDriverObject）设备或卷的句柄，彻底杜绝内核自环递归。
 *   - PT-02（零裸指针解引用）: SET_EXTENTS / CLEAR_EXTENTS 仅在受 ContextTableMutex 保护的卷活跃
 *     ContextList 中按 UserContext 匹配常规主文件 FSP_FILE_NODE，绝不将 UserContext 当裸指针解引用。
 *   - PT-03（热路径无全局锁 + 零拷贝）: 无映射文件仅单次原子空指针判断；命中后脱离锁对不可变
 *     有序 Extent 快照做 O(log N) 二分查找，复用上层 Irp->MdlAddress 构造异步下层 IRP_MJ_READ/WRITE，
 *     下层完成例程返回 STATUS_MORE_PROCESSING_REQUIRED 并直接完成上层 IRP。
 *   - PT-04（取消与完成 2-Gate 防双重完成 / UAF）: CancelLock 保护 SubIrp 指针并在完成前摘除；
 *     IoSetCancelRoutine 与 CancelDone 原子门控保证 UpperIrp 严格完成一次且 SubIrp 释放早于 MDL 解锁。
 *   - PT-05（IRQL 与 HVCI 合规）: 全部内核池使用 NonPagedPoolNx；DISPATCH_LEVEL 下不调用分页代码，
 *     上层 IRP 立即完成而 PASSIVE 对象解引用交由内联 IO_WORKITEM 异步收尾，驱动卸载前由 IoRundown 排空。
 */

#include <sys/driver.h>
#include <ntintsafe.h>

#define FSP_PASSTHROUGH_POOL_TAG        'TpsF'

typedef struct _FSP_PASSTHROUGH_BACKING
{
    volatile LONG RefCount;
    volatile LONG Unregistered;
    EX_RUNDOWN_REF Rundown;
    UINT32 BackingId;
    UINT32 AccessFlags;
    UINT32 AlignmentRequirement;
    UINT32 SectorSize;
    PFILE_OBJECT FileObject;
    PDEVICE_OBJECT TargetDeviceObject;
} FSP_PASSTHROUGH_BACKING;

typedef struct _FSP_PASSTHROUGH_EXTENT_ENTRY
{
    UINT64 FileOffset;
    UINT64 EndOffset;
    UINT64 Length;
    UINT64 PhysOffset;
    UINT32 BackingId;
    UINT32 Flags;
    FSP_PASSTHROUGH_BACKING *Backing;
} FSP_PASSTHROUGH_EXTENT_ENTRY;

typedef struct _FSP_PASSTHROUGH_MAP
{
    volatile LONG RefCount;
    UINT32 ExtentCount;
    UINT32 BackingRefCount;
    UINT32 Pad0;
    EX_RUNDOWN_REF IoRundown;
    FSP_PASSTHROUGH_BACKING **ReferencedBackings;
    FSP_PASSTHROUGH_EXTENT_ENTRY Extents[];
} FSP_PASSTHROUGH_MAP;

typedef struct _FSP_PASSTHROUGH_VOLUME
{
    PDEVICE_OBJECT FsvolDeviceObject;
    EX_PUSH_LOCK AdminLock;
    KSPIN_LOCK MapSwapLock;
    LIST_ENTRY MappedNodeList;          /* 仅挂接 PassthroughMap != NULL 的非分页节点，零分配确定性清理 */
    PEX_RUNDOWN_REF_CACHE_AWARE IoRundown;
    KEVENT StopDoneEvent;
    volatile LONG Stopped;
    UINT32 NextBackingId;
    FSP_PASSTHROUGH_BACKING *Backings[FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME];
    volatile LONG BackingCount;
    volatile LONG ExtentsMapped;
    volatile LONG ActiveDirectIrps;
    volatile LONG64 DirectReads;
    volatile LONG64 DirectWrites;
    volatile LONG64 DirectBytesRead;
    volatile LONG64 DirectBytesWritten;
    volatile LONG64 FallbackUnmapped;
    volatile LONG64 FallbackUnaligned;
    volatile LONG64 FallbackWriteDenied;
    volatile LONG64 IoErrors;
} FSP_PASSTHROUGH_VOLUME;

typedef struct _FSP_PASSTHROUGH_DIRECT_CTX
{
    PDEVICE_OBJECT FsvolDeviceObject;
    FSP_PASSTHROUGH_VOLUME *Volume;
    FSP_FILE_NODE *FileNode;
    PERESOURCE MainResource;            /* 预先缓存 NonPagedPoolNx 资源指针，DISPATCH_LEVEL 绝不解引用分页 FileNode */
    PERESOURCE PagingIoResource;
    PFILE_OBJECT UpperFileObject;
    PIRP UpperIrp;
    FSP_PASSTHROUGH_MAP *Map;
    FSP_PASSTHROUGH_BACKING *Backing;

    KSPIN_LOCK CancelLock;
    PIRP SubIrp;
    PIRP SubIrpDeferredFree;
    BOOLEAN CancelActive;
    UCHAR Pad1[3];
    volatile LONG CancelDone;

    LARGE_INTEGER FileOffset;
    ULONG RequestLength;
    BOOLEAN IsWrite;
    BOOLEAN PagingIo;
    BOOLEAN SynchronousIo;
    UCHAR Pad0;

    NTSTATUS FinalStatus;
    ULONG_PTR FinalInformation;

    PIO_WORKITEM WorkItem;
    /* 紧随其后预留 IoSizeofWorkItem() 字节供 IoInitializeWorkItem 就地使用 */
} FSP_PASSTHROUGH_DIRECT_CTX;

static inline PVOID FspPassthroughAllocNonPaged(SIZE_T Size)
{
    return ExAllocatePoolWithTag(NonPagedPoolNx, Size, FSP_PASSTHROUGH_POOL_TAG);
}

/* [长期有效] FSP_PASSTHROUGH_DIRECT_CTX 全局 NonPagedPoolNx Lookaside 缓存池（消除直通热路径池分配开销） */
static NPAGED_LOOKASIDE_LIST FspPassthroughCtxLookaside;
static SIZE_T FspPassthroughCtxAllocSize = 0;
static BOOLEAN FspPassthroughCtxLookasideInitialized = FALSE;

VOID FspPassthroughDriverInitialize(VOID)
{
    ULONG LookasideFlags = FspIsNtDdiVersionAvailable(NTDDI_WIN8) ? POOL_NX_ALLOCATION : 0;
    FspPassthroughCtxAllocSize =
        FSP_FSCTL_ALIGN_UP(sizeof(FSP_PASSTHROUGH_DIRECT_CTX), 8) + IoSizeofWorkItem();
    ExInitializeNPagedLookasideList(
        &FspPassthroughCtxLookaside,
        0, 0,
        LookasideFlags,
        FspPassthroughCtxAllocSize,
        FSP_PASSTHROUGH_POOL_TAG,
        0);
    FspPassthroughCtxLookasideInitialized = TRUE;
}

VOID FspPassthroughDriverFinalize(VOID)
{
    PAGED_CODE();

    if (FspPassthroughCtxLookasideInitialized)
    {
        ExDeleteNPagedLookasideList(&FspPassthroughCtxLookaside);
        FspPassthroughCtxLookasideInitialized = FALSE;
    }
}

static inline FSP_PASSTHROUGH_DIRECT_CTX *FspPassthroughAllocCtx(VOID)
{
    if (FspPassthroughCtxLookasideInitialized)
        return (FSP_PASSTHROUGH_DIRECT_CTX *)ExAllocateFromNPagedLookasideList(&FspPassthroughCtxLookaside);
    SIZE_T Sz = FSP_FSCTL_ALIGN_UP(sizeof(FSP_PASSTHROUGH_DIRECT_CTX), 8) + IoSizeofWorkItem();
    return (FSP_PASSTHROUGH_DIRECT_CTX *)FspPassthroughAllocNonPaged(Sz);
}

static inline VOID FspPassthroughFreeCtx(FSP_PASSTHROUGH_DIRECT_CTX *Ctx)
{
    if (0 == Ctx)
        return;
    if (FspPassthroughCtxLookasideInitialized)
        ExFreeToNPagedLookasideList(&FspPassthroughCtxLookaside, Ctx);
    else
        ExFreePoolWithTag(Ctx, FSP_PASSTHROUGH_POOL_TAG);
}

/* <= DISPATCH_LEVEL 无锁快速解引用：仅当 RefCount > 1 时递减返回 TRUE，绝不在高 IRQL 触发归零释放 */
static inline BOOLEAN FspPassthroughTryReleaseRefFast(volatile LONG *PRefCount)
{
    for (;;)
    {
        LONG Cur = ReadAcquire(PRefCount);
        if (Cur <= 1L)
            return FALSE;
        if (InterlockedCompareExchange(PRefCount, Cur - 1L, Cur) == Cur)
            return TRUE;
    }
}

/* ==================== 锁与引用计数辅助 ==================== */

static inline VOID FspPassthroughAdminLock(FSP_PASSTHROUGH_VOLUME *Vol)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Vol->AdminLock);
}

static inline VOID FspPassthroughAdminUnlock(FSP_PASSTHROUGH_VOLUME *Vol)
{
    ExReleasePushLockExclusive(&Vol->AdminLock);
    KeLeaveCriticalRegion();
}

static inline VOID FspPassthroughBackingAddRef(FSP_PASSTHROUGH_BACKING *Backing)
{
    InterlockedIncrement(&Backing->RefCount);
}

/* 必须在 PASSIVE_LEVEL 调用（涉及 ObDereferenceObject(FILE_OBJECT)） */
static VOID FspPassthroughBackingRelease(FSP_PASSTHROUGH_BACKING *Backing)
{
    ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    if (0 == Backing)
        return;
    if (0 != InterlockedDecrement(&Backing->RefCount))
        return;

    if (0 != Backing->FileObject)
    {
        ObDereferenceObject(Backing->FileObject);
        Backing->FileObject = 0;
    }
    Backing->TargetDeviceObject = 0;
    ExFreePoolWithTag(Backing, FSP_PASSTHROUGH_POOL_TAG);
}

/* 必须在 PASSIVE_LEVEL 调用（涉及释放全部 ReferencedBackings） */
static VOID FspPassthroughMapRelease(FSP_PASSTHROUGH_MAP *Map)
{
    ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    if (0 == Map)
        return;
    if (0 != InterlockedDecrement(&Map->RefCount))
        return;

    if (0 != Map->ReferencedBackings)
    {
        for (UINT32 i = 0; i < Map->BackingRefCount; i++)
            FspPassthroughBackingRelease(Map->ReferencedBackings[i]);
        ExFreePoolWithTag(Map->ReferencedBackings, FSP_PASSTHROUGH_POOL_TAG);
        Map->ReferencedBackings = 0;
    }
    ExFreePoolWithTag(Map, FSP_PASSTHROUGH_POOL_TAG);
}

/* 非分页安全释放 FileNode 共享/排他 Full 锁（仅访问非分页 Ctx 缓存的 ERESOURCE 指针，安全支持 DISPATCH_LEVEL） */
static VOID FspPassthroughReleaseFileNodeOwner(
    FSP_PASSTHROUGH_DIRECT_CTX *Ctx)
{
    ERESOURCE_THREAD OwnerThread = (ERESOURCE_THREAD)((UINT_PTR)Ctx | 3);

#if !defined(FSP_FILE_NODE_NO_PGIO)
    if (0 != Ctx->PagingIoResource)
        ExReleaseResourceForThreadLite(Ctx->PagingIoResource, OwnerThread);
#endif
    if (0 != Ctx->MainResource)
        ExReleaseResourceForThreadLite(Ctx->MainResource, OwnerThread);

    FspIrpSetFlags(Ctx->UpperIrp, FspIrpFlags(Ctx->UpperIrp) & (~FspFileNodeAcquireFull & 3));
}

/* 检查目标映射是否引用指定 Backing */
static BOOLEAN FspPassthroughMapReferencesBacking(
    const FSP_PASSTHROUGH_MAP *Map,
    const FSP_PASSTHROUGH_BACKING *Backing)
{
    if (0 == Map || 0 == Backing || 0 == Map->ReferencedBackings)
        return FALSE;

    for (UINT32 i = 0; i < Map->BackingRefCount; i++)
    {
        if (Map->ReferencedBackings[i] == Backing)
            return TRUE;
    }
    return FALSE;
}

/*
 * 原子替换 FileNode->PassthroughMap 并等待旧映射的在途直通 IRP 排空后释放旧映射。
 * 必须在 PASSIVE_LEVEL 调用，且不获取 AdminLock（可在任意 FileNode 锁状态下安全调用）。
 * 当 CheckGen==TRUE 时，若并发失效已推进 PassthroughGen，则拒绝发布并返回 FALSE（防止 APPEND 重放旧映射）。
 */
static BOOLEAN FspPassthroughSwapFileNodeMap(
    FSP_PASSTHROUGH_VOLUME *Vol,
    FSP_FILE_NODE *FileNode,
    FSP_PASSTHROUGH_MAP *NewMap,
    const FSP_PASSTHROUGH_BACKING *OnlyIfReferencesBacking,
    BOOLEAN CheckGen,
    UINT64 ExpectedGen)
{
    ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    FSP_FILE_NODE_NONPAGED *Np = FileNode->NonPaged;
    if (0 == Np)
        return TRUE;

    FSP_PASSTHROUGH_MAP *OldMap = 0;
    KIRQL Irql;

    KeAcquireSpinLock(&Vol->MapSwapLock, &Irql);
    if (CheckGen && Np->PassthroughGen != ExpectedGen)
    {
        KeReleaseSpinLock(&Vol->MapSwapLock, Irql);
        return FALSE;
    }

    FSP_PASSTHROUGH_MAP *Current = (FSP_PASSTHROUGH_MAP *)Np->PassthroughMap;
    if (0 != OnlyIfReferencesBacking && !FspPassthroughMapReferencesBacking(Current, OnlyIfReferencesBacking))
    {
        KeReleaseSpinLock(&Vol->MapSwapLock, Irql);
        return TRUE;
    }

    OldMap = Current;
    WritePointerRelease((PVOID volatile *)&Np->PassthroughMap, NewMap);
    Np->PassthroughGen++;

    if (0 != NewMap)
    {
        if (!Np->PassthroughOnList)
        {
            InsertTailList(&Vol->MappedNodeList, &Np->PassthroughListEntry);
            Np->PassthroughOnList = TRUE;
        }
    }
    else if (Np->PassthroughOnList)
    {
        RemoveEntryList(&Np->PassthroughListEntry);
        Np->PassthroughOnList = FALSE;
    }

    LONG OldCount = (0 != OldMap) ? (LONG)OldMap->ExtentCount : 0;
    LONG NewCount = (0 != NewMap) ? (LONG)NewMap->ExtentCount : 0;
    if (NewCount != OldCount)
        InterlockedExchangeAdd(&Vol->ExtentsMapped, NewCount - OldCount);
    KeReleaseSpinLock(&Vol->MapSwapLock, Irql);

    if (0 != OldMap)
    {
        ExWaitForRundownProtectionRelease(&OldMap->IoRundown);
        FspPassthroughMapRelease(OldMap);
    }
    return TRUE;
}

/* ==================== 卷生命周期初始化 / 停止 / 销毁 ==================== */

NTSTATUS FspPassthroughVolumeInit(PDEVICE_OBJECT FsvolDeviceObject)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    FSP_PASSTHROUGH_VOLUME *Vol = (FSP_PASSTHROUGH_VOLUME *)FspPassthroughAllocNonPaged(sizeof(*Vol));
    if (0 == Vol)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(Vol, sizeof(*Vol));
    Vol->FsvolDeviceObject = FsvolDeviceObject;
    ExInitializePushLock(&Vol->AdminLock);
    KeInitializeSpinLock(&Vol->MapSwapLock);
    InitializeListHead(&Vol->MappedNodeList);
    KeInitializeEvent(&Vol->StopDoneEvent, NotificationEvent, FALSE);
    Vol->IoRundown = ExAllocateCacheAwareRundownProtection(
        NonPagedPoolNx, FSP_PASSTHROUGH_POOL_TAG);
    if (0 == Vol->IoRundown)
    {
        ExFreePoolWithTag(Vol, FSP_PASSTHROUGH_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Ext->Passthrough = Vol;
    Ext->InitDonePassthrough = 1;
    return STATUS_SUCCESS;
}

/* 零内存分配确定性清理全卷（或指定 Backing）的映射：永不因 OOM 遗漏任何节点 */
static VOID FspPassthroughClearAllFilesLocked(
    FSP_PASSTHROUGH_VOLUME *Vol,
    const FSP_PASSTHROUGH_BACKING *OnlyIfReferencesBacking)
{
    for (;;)
    {
        FSP_PASSTHROUGH_MAP *OldMap = 0;
        KIRQL Irql;

        KeAcquireSpinLock(&Vol->MapSwapLock, &Irql);
        for (PLIST_ENTRY E = Vol->MappedNodeList.Flink;
             E != &Vol->MappedNodeList;
             E = E->Flink)
        {
            FSP_FILE_NODE_NONPAGED *Np =
                CONTAINING_RECORD(E, FSP_FILE_NODE_NONPAGED, PassthroughListEntry);
            FSP_PASSTHROUGH_MAP *Cur = (FSP_PASSTHROUGH_MAP *)Np->PassthroughMap;
            if (0 != Cur &&
                (0 == OnlyIfReferencesBacking ||
                 FspPassthroughMapReferencesBacking(Cur, OnlyIfReferencesBacking)))
            {
                OldMap = Cur;
                WritePointerRelease((PVOID volatile *)&Np->PassthroughMap, 0);
                Np->PassthroughGen++;
                RemoveEntryList(&Np->PassthroughListEntry);
                Np->PassthroughOnList = FALSE;
                InterlockedExchangeAdd(&Vol->ExtentsMapped, -(LONG)OldMap->ExtentCount);
                break;
            }
        }
        KeReleaseSpinLock(&Vol->MapSwapLock, Irql);

        if (0 == OldMap)
            break;

        ExWaitForRundownProtectionRelease(&OldMap->IoRundown);
        FspPassthroughMapRelease(OldMap);
    }
}

VOID FspPassthroughVolumeStop(PDEVICE_OBJECT FsvolDeviceObject)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    FSP_PASSTHROUGH_VOLUME *Vol = Ext->Passthrough;
    if (!Ext->InitDonePassthrough || 0 == Vol)
        return;

    if (0 != InterlockedExchange(&Vol->Stopped, 1))
    {
        /* 幂等等待首个 Stop 完成排空，绝不重复调用 ExWaitForRundownProtectionReleaseCacheAware */
        KeWaitForSingleObject(&Vol->StopDoneEvent, Executive, KernelMode, FALSE, 0);
        return;
    }

    FSP_PASSTHROUGH_BACKING *DetachedBackings[FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME];
    ULONG DetachedCount = 0;

    FspPassthroughAdminLock(Vol);

    /* 先摘除全部活跃文件的 Extent 映射并等待其排空 */
    FspPassthroughClearAllFilesLocked(Vol, 0);

    /* 再摘除全部 Backing 槽位并标记 Unregistered */
    for (ULONG i = 0; i < FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME; i++)
    {
        if (0 != Vol->Backings[i])
        {
            FSP_PASSTHROUGH_BACKING *B = Vol->Backings[i];
            Vol->Backings[i] = 0;
            InterlockedExchange(&B->Unregistered, 1);
            InterlockedDecrement(&Vol->BackingCount);
            DetachedBackings[DetachedCount++] = B;
        }
    }

    FspPassthroughAdminUnlock(Vol);

    /* 等待卷级所有在途直通 IRP 及 WorkItem 彻底退出（全局严格执行一次） */
    if (0 != Vol->IoRundown)
        ExWaitForRundownProtectionReleaseCacheAware(Vol->IoRundown);

    /* 等待每个 Backing 排空并释放卷槽位持有的最终引用 */
    for (ULONG i = 0; i < DetachedCount; i++)
    {
        ExWaitForRundownProtectionRelease(&DetachedBackings[i]->Rundown);
        FspPassthroughBackingRelease(DetachedBackings[i]);
    }

    KeSetEvent(&Vol->StopDoneEvent, IO_NO_INCREMENT, FALSE);
}

VOID FspPassthroughVolumeFini(PDEVICE_OBJECT FsvolDeviceObject)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    FSP_PASSTHROUGH_VOLUME *Vol = Ext->Passthrough;
    if (!Ext->InitDonePassthrough || 0 == Vol)
        return;

    /* 确保 IoRundown 已且仅排空一次后再释放对象 */
    FspPassthroughVolumeStop(FsvolDeviceObject);

    if (0 != Vol->IoRundown)
    {
        ExFreeCacheAwareRundownProtection(Vol->IoRundown);
        Vol->IoRundown = 0;
    }

    Ext->Passthrough = 0;
    Ext->InitDonePassthrough = 0;
    ExFreePoolWithTag(Vol, FSP_PASSTHROUGH_POOL_TAG);
}

VOID FspPassthroughInvalidateFileNode(FSP_FILE_NODE *FileNode)
{
    PAGED_CODE();

    if (0 == FileNode)
        return;

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FileNode->FsvolDeviceObject);
    FSP_PASSTHROUGH_VOLUME *Vol = Ext->Passthrough;
    if (!Ext->InitDonePassthrough || 0 == Vol)
        return;

    /* 即使当前 PassthroughMap 为空亦推进 PassthroughGen，彻底阻断并发 APPEND 发布陈旧前缀 */
    (VOID)FspPassthroughSwapFileNodeMap(Vol, FileNode, 0, 0, FALSE, 0);
}

/* ==================== 数据路径：异步完成、取消与零拷贝转发 ==================== */

static VOID FspPassthroughFinalizeCtxPassive(FSP_PASSTHROUGH_DIRECT_CTX *Ctx)
{
    ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    PDEVICE_OBJECT FsvolDeviceObject = Ctx->FsvolDeviceObject;
    FSP_PASSTHROUGH_VOLUME *Vol = Ctx->Volume;
    FSP_PASSTHROUGH_MAP *Map = Ctx->Map;
    FSP_PASSTHROUGH_BACKING *Backing = Ctx->Backing;

    if (0 != Backing)
        FspPassthroughBackingRelease(Backing);
    if (0 != Map)
        FspPassthroughMapRelease(Map);

    if (0 != Ctx->WorkItem)
    {
        IoUninitializeWorkItem(Ctx->WorkItem);
        Ctx->WorkItem = 0;
    }

    FspPassthroughFreeCtx(Ctx);

    /* 先释放卷级 IoRundown，再归还 FsvolDeviceObject 引用（防止最后 1 个引用触发 FspPassthroughVolumeFini 自锁） */
    ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
    FspDeviceDereference(FsvolDeviceObject);
}

static VOID FspPassthroughFinalizeWork(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    FspPassthroughFinalizeCtxPassive((FSP_PASSTHROUGH_DIRECT_CTX *)Context);
}

static VOID FspPassthroughCompleteUpperIrp(FSP_PASSTHROUGH_DIRECT_CTX *Ctx)
{
    FSP_PASSTHROUGH_VOLUME *Vol = Ctx->Volume;
    PIRP UpperIrp = Ctx->UpperIrp;
    NTSTATUS Status = Ctx->FinalStatus;
    ULONG_PTR Info = Ctx->FinalInformation;

    if (Info > Ctx->RequestLength)
        Info = Ctx->RequestLength;

    InterlockedDecrement(&Vol->ActiveDirectIrps);

    if (NT_SUCCESS(Status))
    {
        if (Ctx->IsWrite)
        {
            InterlockedIncrement64(&Vol->DirectWrites);
            InterlockedExchangeAdd64(&Vol->DirectBytesWritten, (LONG64)Info);
        }
        else
        {
            InterlockedIncrement64(&Vol->DirectReads);
            InterlockedExchangeAdd64(&Vol->DirectBytesRead, (LONG64)Info);
        }

        if (!Ctx->PagingIo)
        {
            if (Ctx->SynchronousIo)
            {
                Ctx->UpperFileObject->CurrentByteOffset.QuadPart =
                    Ctx->FileOffset.QuadPart + (LONGLONG)Info;
            }
            if (Ctx->IsWrite && !FlagOn(Ctx->UpperFileObject->Flags, FO_FILE_MODIFIED))
                InterlockedOr((volatile LONG *)&Ctx->UpperFileObject->Flags, FO_FILE_MODIFIED);
        }
    }
    else
    {
        InterlockedIncrement64(&Vol->IoErrors);
        Info = 0;
    }

    /* 下层 SubIrp 已回收且 DMA 已结束：先释放 Backing/Map Rundown，解除管理面等待 */
    ExReleaseRundownProtection(&Ctx->Backing->Rundown);
    ExReleaseRundownProtection(&Ctx->Map->IoRundown);

    /* 非分页释放 FileNode Full 锁（仅访问非分页 Ctx 字段） */
    FspPassthroughReleaseFileNodeOwner(Ctx);

    /* 清理上层 IRP 私有上下文并立即完成上层 IRP（DISPATCH_LEVEL 亦零延迟完成；此后绝不再访问 FileNode 或 UpperIrp） */
    UpperIrp->Tail.Overlay.DriverContext[3] = 0;
    UpperIrp->IoStatus.Status = Status;
    UpperIrp->IoStatus.Information = Info;
    IoCompleteRequest(UpperIrp, FSP_IO_INCREMENT);

    /* [长期有效] 99.999% 稳态热路径在 <= DISPATCH_LEVEL 内联完成全部非分页引用归还与 Lookaside 回收，
     * 彻底消除 IoQueueWorkItem 与跨核 HalpInterruptSendIpi；仅在 Backing/Map/DeviceObject 引用恰好归零
     * （并发卸载/注销/换映射的 0.001% 冷路径）时才投递 IO_WORKITEM 到 PASSIVE_LEVEL 执行最终销毁。 */
    PDEVICE_OBJECT FsvolDeviceObject = Ctx->FsvolDeviceObject;
    BOOLEAN NeedPassive = FALSE;

    if (0 != Ctx->Backing)
    {
        if (FspPassthroughTryReleaseRefFast(&Ctx->Backing->RefCount))
            Ctx->Backing = 0;
        else
            NeedPassive = TRUE;
    }

    if (0 != Ctx->Map)
    {
        if (FspPassthroughTryReleaseRefFast(&Ctx->Map->RefCount))
            Ctx->Map = 0;
        else
            NeedPassive = TRUE;
    }

    if (!NeedPassive && FspDeviceTryDereferenceFast(FsvolDeviceObject))
    {
        FspPassthroughFreeCtx(Ctx);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return;
    }

    if (PASSIVE_LEVEL == KeGetCurrentIrql())
    {
        FspPassthroughFinalizeCtxPassive(Ctx);
    }
    else
    {
        Ctx->WorkItem = (PIO_WORKITEM)((PUINT8)Ctx +
            FSP_FSCTL_ALIGN_UP(sizeof(FSP_PASSTHROUGH_DIRECT_CTX), 8));
        IoInitializeWorkItem(FsvolDeviceObject, Ctx->WorkItem);
        IoQueueWorkItem(Ctx->WorkItem, FspPassthroughFinalizeWork, DelayedWorkQueue, Ctx);
    }
}

static inline VOID FspPassthroughFreeSubIrp(FSP_PASSTHROUGH_DIRECT_CTX *Ctx, PIRP SubIrp)
{
    if (0 == SubIrp)
        return;
    /* 归还借用的上层 MDL 前将其从 SubIrp 摘除，再释放 SubIrp（防止解锁/释放上层 MDL） */
    if (SubIrp->MdlAddress == Ctx->UpperIrp->MdlAddress)
        SubIrp->MdlAddress = 0;
    IoFreeIrp(SubIrp);
}

static VOID FspPassthroughCancelRoutine(PDEVICE_OBJECT DeviceObject, PIRP UpperIrp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    FSP_PASSTHROUGH_DIRECT_CTX *Ctx =
        (FSP_PASSTHROUGH_DIRECT_CTX *)UpperIrp->Tail.Overlay.DriverContext[3];
    IoReleaseCancelSpinLock(UpperIrp->CancelIrql);

    if (0 == Ctx)
        return;

    /* 锁内捕获 SubIrp 并标记 CancelActive，锁外调用 IoCancelIrp，彻底杜绝同步完成重入自旋锁死锁 */
    KIRQL Irql;
    KeAcquireSpinLock(&Ctx->CancelLock, &Irql);
    PIRP SubToCancel = Ctx->SubIrp;
    if (0 != SubToCancel)
        Ctx->CancelActive = TRUE;
    KeReleaseSpinLock(&Ctx->CancelLock, Irql);

    if (0 != SubToCancel)
    {
        IoCancelIrp(SubToCancel);

        KeAcquireSpinLock(&Ctx->CancelLock, &Irql);
        Ctx->CancelActive = FALSE;
        PIRP DeferredFree = Ctx->SubIrpDeferredFree;
        Ctx->SubIrpDeferredFree = 0;
        KeReleaseSpinLock(&Ctx->CancelLock, Irql);

        FspPassthroughFreeSubIrp(Ctx, DeferredFree);
    }

    /* 2-Gate 原子交接：若 CompletionRoutine 已回收 SubIrp 并先行退出，由此处完成 UpperIrp */
    if (2 == InterlockedIncrement(&Ctx->CancelDone))
        FspPassthroughCompleteUpperIrp(Ctx);
}

static NTSTATUS FspPassthroughSubIrpCompletion(
    PDEVICE_OBJECT DeviceObject,
    PIRP SubIrp,
    PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    FSP_PASSTHROUGH_DIRECT_CTX *Ctx = (FSP_PASSTHROUGH_DIRECT_CTX *)Context;
    KIRQL Irql;

    Ctx->FinalStatus = SubIrp->IoStatus.Status;
    Ctx->FinalInformation = SubIrp->IoStatus.Information;

    /* 先在 CancelLock 下摘除 SubIrp；若 CancelRoutine 正在锁外执行 IoCancelIrp，则延迟交由其释放 SubIrp */
    KeAcquireSpinLock(&Ctx->CancelLock, &Irql);
    PIRP FreeNow = Ctx->SubIrp;
    Ctx->SubIrp = 0;
    if (Ctx->CancelActive)
    {
        Ctx->SubIrpDeferredFree = (0 != FreeNow) ? FreeNow : SubIrp;
        FreeNow = 0;
    }
    else if (0 == FreeNow)
    {
        FreeNow = SubIrp;
    }
    KeReleaseSpinLock(&Ctx->CancelLock, Irql);

    FspPassthroughFreeSubIrp(Ctx, FreeNow);

    /* 尝试摘除上层取消例程；若返回非空则取消例程绝不会被调用，直接独占完成 */
    if (0 != IoSetCancelRoutine(Ctx->UpperIrp, 0))
    {
        FspPassthroughCompleteUpperIrp(Ctx);
    }
    else if (2 == InterlockedIncrement(&Ctx->CancelDone))
    {
        /* 取消例程已被系统触发且先于此处退出，由此处执行唯一完成 */
        FspPassthroughCompleteUpperIrp(Ctx);
    }

    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* 有序不重叠 Extent 数组 O(log N) 二分查找：要求 [Offset, Offset + Length) 完整落在单条 Extent 内 */
static const FSP_PASSTHROUGH_EXTENT_ENTRY *FspPassthroughLookupExtent(
    const FSP_PASSTHROUGH_MAP *Map,
    UINT64 Offset,
    UINT64 Length)
{
    if (0 == Map || 0 == Map->ExtentCount || 0 == Length)
        return 0;
    if (Offset > MAXUINT64 - Length)
        return 0;

    UINT64 ReqEnd = Offset + Length;
    UINT32 Lo = 0;
    UINT32 Hi = Map->ExtentCount;

    while (Lo < Hi)
    {
        UINT32 Mid = Lo + ((Hi - Lo) >> 1);
        const FSP_PASSTHROUGH_EXTENT_ENTRY *E = &Map->Extents[Mid];
        if (Offset < E->FileOffset)
        {
            Hi = Mid;
        }
        else if (Offset >= E->EndOffset)
        {
            Lo = Mid + 1U;
        }
        else
        {
            /* Offset 落入 E：[E->FileOffset, E->EndOffset)；检查是否完整覆盖不跨段 */
            return (ReqEnd <= E->EndOffset) ? E : 0;
        }
    }
    return 0;
}

/* 核心直通尝试（读/写共享）：返回 TRUE 表示已接管 Irp 并设置 *PResult = STATUS_PENDING */
static BOOLEAN FspPassthroughTryDirectIo(
    PDEVICE_OBJECT FsvolDeviceObject,
    FSP_FILE_NODE *FileNode,
    PFILE_OBJECT FileObject,
    PIRP UpperIrp,
    LARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN IsWrite,
    NTSTATUS *PResult)
{
    /* 快速短路：无映射文件单次原子读即返回，零锁零开销（访问非分页 NonPaged 结构体） */
    FSP_FILE_NODE_NONPAGED *Np = FileNode->NonPaged;
    if (0 == Np || 0 == ReadPointerAcquire((PVOID volatile *)&Np->PassthroughMap))
        return FALSE;

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    FSP_PASSTHROUGH_VOLUME *Vol = Ext->Passthrough;
    if (!Ext->InitDonePassthrough || 0 == Vol || 0 != ReadAcquire(&Vol->Stopped))
        return FALSE;

    if (0 == Length ||
        Length > FSP_PASSTHROUGH_MAX_DIRECT_IO_LENGTH ||
        0 > FileOffset.QuadPart ||
        0 == UpperIrp->MdlAddress ||
        MmGetMdlByteCount(UpperIrp->MdlAddress) < Length)
    {
        return FALSE;
    }

    UINT64 ReqOffset = (UINT64)FileOffset.QuadPart;
    if (ReqOffset > (UINT64)MAXLONGLONG - (UINT64)Length)
        return FALSE;

    /* 保持与文件大小边界严格一致：超 EOF 或未知文件大小时回退常规路径 */
    UINT64 CurFileSize = (UINT64)FileNode->Header.FileSize.QuadPart;
    if (CurFileSize > (UINT64)MAXLONGLONG || ReqOffset + Length > CurFileSize)
        return FALSE;

    if (!ExAcquireRundownProtectionCacheAware(Vol->IoRundown))
        return FALSE;

    /* 极短自旋锁获取当前不可变 Extent Map 快照引用与 IoRundown（仅访问非分页 Np） */
    FSP_PASSTHROUGH_MAP *Map = 0;
    KIRQL Irql;
    KeAcquireSpinLock(&Vol->MapSwapLock, &Irql);
    FSP_PASSTHROUGH_MAP *CurrentMap = (FSP_PASSTHROUGH_MAP *)Np->PassthroughMap;
    if (0 != CurrentMap && ExAcquireRundownProtection(&CurrentMap->IoRundown))
    {
        InterlockedIncrement(&CurrentMap->RefCount);
        Map = CurrentMap;
    }
    KeReleaseSpinLock(&Vol->MapSwapLock, Irql);

    if (0 == Map)
    {
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    /* 无锁 O(log N) 二分查找 */
    const FSP_PASSTHROUGH_EXTENT_ENTRY *Extent = FspPassthroughLookupExtent(Map, ReqOffset, Length);
    if (0 == Extent)
    {
        InterlockedIncrement64(&Vol->FallbackUnmapped);
        ExReleaseRundownProtection(&Map->IoRundown);
        FspPassthroughMapRelease(Map);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    UINT32 NeedFlag = IsWrite ? FSP_PASSTHROUGH_EXTENT_FLAG_WRITE : FSP_PASSTHROUGH_EXTENT_FLAG_READ;
    if (0 == (Extent->Flags & NeedFlag))
    {
        if (IsWrite)
            InterlockedIncrement64(&Vol->FallbackWriteDenied);
        else
            InterlockedIncrement64(&Vol->FallbackUnmapped);
        ExReleaseRundownProtection(&Map->IoRundown);
        FspPassthroughMapRelease(Map);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    FSP_PASSTHROUGH_BACKING *Backing = Extent->Backing;
    if (0 == Backing ||
        0 != ReadAcquire(&Backing->Unregistered) ||
        !ExAcquireRundownProtection(&Backing->Rundown))
    {
        InterlockedIncrement64(&Vol->FallbackUnmapped);
        ExReleaseRundownProtection(&Map->IoRundown);
        FspPassthroughMapRelease(Map);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    UINT32 NeedAccess = IsWrite ? FSP_PASSTHROUGH_ACCESS_WRITE : FSP_PASSTHROUGH_ACCESS_READ;
    if (0 == (Backing->AccessFlags & NeedAccess))
    {
        if (IsWrite)
            InterlockedIncrement64(&Vol->FallbackWriteDenied);
        else
            InterlockedIncrement64(&Vol->FallbackUnmapped);
        ExReleaseRundownProtection(&Backing->Rundown);
        ExReleaseRundownProtection(&Map->IoRundown);
        FspPassthroughMapRelease(Map);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    UINT64 PhysOffset = Extent->PhysOffset + (ReqOffset - Extent->FileOffset);
    UINT32 SectorMask = Backing->SectorSize - 1U;
    if (0 != (PhysOffset & SectorMask) ||
        0 != (Length & SectorMask) ||
        0 != (MmGetMdlByteOffset(UpperIrp->MdlAddress) & Backing->AlignmentRequirement))
    {
        InterlockedIncrement64(&Vol->FallbackUnaligned);
        ExReleaseRundownProtection(&Backing->Rundown);
        ExReleaseRundownProtection(&Map->IoRundown);
        FspPassthroughMapRelease(Map);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    /* 从 NonPagedPoolNx Lookaside 缓存池分配直通上下文（冷路径需要时按需就地初始化尾部预留的 IO_WORKITEM） */
    FSP_PASSTHROUGH_DIRECT_CTX *Ctx = FspPassthroughAllocCtx();
    if (0 == Ctx)
    {
        ExReleaseRundownProtection(&Backing->Rundown);
        ExReleaseRundownProtection(&Map->IoRundown);
        FspPassthroughMapRelease(Map);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    PIRP SubIrp = IoAllocateIrp(Backing->TargetDeviceObject->StackSize, FALSE);
    if (0 == SubIrp)
    {
        FspPassthroughFreeCtx(Ctx);
        ExReleaseRundownProtection(&Backing->Rundown);
        ExReleaseRundownProtection(&Map->IoRundown);
        FspPassthroughMapRelease(Map);
        ExReleaseRundownProtectionCacheAware(Vol->IoRundown);
        return FALSE;
    }

    /* 准备上下文与对象引用：此后不再可能因资源不足回退，正式接管 UpperIrp */
    if (0 != FspIrpRequest(UpperIrp))
    {
        /* 若上层 IRP 经由 FspWqRepostIrpWorkItem 重投递，接管前在 PASSIVE_LEVEL 清理残留 Request/WorkItem 防池泄漏 */
        FspIopDeleteRequest(FspIrpRequest(UpperIrp));
        FspIrpSetRequest(UpperIrp, 0);
    }

    RtlZeroMemory(Ctx, sizeof(*Ctx));

    /* 注意：UpperIrp 完成前由 UpperFileObject 保证 FileNode 存活，且 FCB 锁释放完毕并 IoCompleteRequest 后
     * 绝不再触碰分页 FileNode，从而无需在热路径对分页 FileNode 增减 RefCount。 */
    FspPassthroughBackingAddRef(Backing);

    FSP_FILE_NODE *LockNode = (0 != FileNode->MainFileNode) ? FileNode->MainFileNode : FileNode;
    Ctx->FsvolDeviceObject = FsvolDeviceObject;
    Ctx->Volume = Vol;
    Ctx->FileNode = FileNode;
    Ctx->MainResource = LockNode->Header.Resource;
    Ctx->PagingIoResource = LockNode->Header.PagingIoResource;
    Ctx->UpperFileObject = FileObject;
    Ctx->UpperIrp = UpperIrp;
    Ctx->Map = Map;
    Ctx->Backing = Backing;
    KeInitializeSpinLock(&Ctx->CancelLock);
    Ctx->SubIrp = SubIrp;
    Ctx->SubIrpDeferredFree = 0;
    Ctx->CancelActive = FALSE;
    Ctx->CancelDone = 0;
    Ctx->FileOffset = FileOffset;
    Ctx->RequestLength = Length;
    Ctx->IsWrite = IsWrite;
    Ctx->PagingIo = BooleanFlagOn(UpperIrp->Flags, IRP_PAGING_IO);
    Ctx->SynchronousIo = BooleanFlagOn(FileObject->Flags, FO_SYNCHRONOUS_IO);

    /* 将 FileNode Full 锁所有权转移给异步上下文 Ctx（与常规路径 Request 所有权语义对称） */
    FspFileNodeSetOwner(FileNode, Full, Ctx);

    /* 构造零拷贝下层 IRP_MJ_READ / IRP_MJ_WRITE（直接复用 UpperIrp->MdlAddress） */
    SubIrp->MdlAddress = UpperIrp->MdlAddress;
    SubIrp->UserBuffer = MmGetMdlVirtualAddress(UpperIrp->MdlAddress);
    SubIrp->Flags = IRP_NOCACHE | (IsWrite ? IRP_WRITE_OPERATION : IRP_READ_OPERATION);
    SubIrp->RequestorMode = KernelMode;
    SubIrp->Tail.Overlay.Thread = PsGetCurrentThread();
    SubIrp->Tail.Overlay.OriginalFileObject = Backing->FileObject;

    PIO_STACK_LOCATION UpperSp = IoGetCurrentIrpStackLocation(UpperIrp);
    PIO_STACK_LOCATION NextSp = IoGetNextIrpStackLocation(SubIrp);
    NextSp->MajorFunction = IsWrite ? IRP_MJ_WRITE : IRP_MJ_READ;
    NextSp->MinorFunction = 0;
    NextSp->Flags = 0;
    if (IsWrite && (FlagOn(FileObject->Flags, FO_WRITE_THROUGH) || FlagOn(UpperSp->Flags, SL_WRITE_THROUGH)))
        NextSp->Flags |= SL_WRITE_THROUGH;
    NextSp->FileObject = Backing->FileObject;
    NextSp->DeviceObject = Backing->TargetDeviceObject;
    if (IsWrite)
    {
        NextSp->Parameters.Write.Length = Length;
        NextSp->Parameters.Write.Key = 0;
        NextSp->Parameters.Write.ByteOffset.QuadPart = (LONGLONG)PhysOffset;
    }
    else
    {
        NextSp->Parameters.Read.Length = Length;
        NextSp->Parameters.Read.Key = 0;
        NextSp->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)PhysOffset;
    }

    IoSetCompletionRoutine(
        SubIrp,
        FspPassthroughSubIrpCompletion,
        Ctx,
        TRUE, TRUE, TRUE);

    /* 更新文件系统统计计数（与常规非缓存路径口径一致） */
    FSP_STATISTICS *Statistics = FspFsvolDeviceStatistics(FsvolDeviceObject);
    if (IsWrite)
    {
        FspStatisticsInc(Statistics, Specific.NonCachedWrites);
        FspStatisticsAdd(Statistics, Specific.NonCachedWriteBytes, Length);
        FspStatisticsInc(Statistics, Specific.NonCachedDiskWrites);
    }
    else
    {
        FspStatisticsInc(Statistics, Specific.NonCachedReads);
        FspStatisticsAdd(Statistics, Specific.NonCachedReadBytes, Length);
        FspStatisticsInc(Statistics, Specific.NonCachedDiskReads);
    }

    InterlockedIncrement(&Vol->ActiveDirectIrps);

    /* 标记上层 IRP Pending 并注册可取消例程 */
    UpperIrp->Tail.Overlay.DriverContext[3] = Ctx;
    IoMarkIrpPending(UpperIrp);
    IoSetCancelRoutine(UpperIrp, FspPassthroughCancelRoutine);

    /* 竞态防护：若上层 IRP 在设置取消例程前已被请求取消，不下发 SubIrp 直接按 2-Gate 取消完成 */
    if (UpperIrp->Cancel)
    {
        if (0 != IoSetCancelRoutine(UpperIrp, 0))
        {
            Ctx->SubIrp = 0;
            FspPassthroughFreeSubIrp(Ctx, SubIrp);
            Ctx->FinalStatus = STATUS_CANCELLED;
            Ctx->FinalInformation = 0;
            FspPassthroughCompleteUpperIrp(Ctx);
            *PResult = STATUS_PENDING;
            return TRUE;
        }
        else
        {
            /* CancelRoutine 已被触发：在 CancelLock 下安全交接 SubIrp，走 2-Gate 唯一完成 */
            KeAcquireSpinLock(&Ctx->CancelLock, &Irql);
            PIRP FreeNow = Ctx->SubIrp;
            Ctx->SubIrp = 0;
            if (Ctx->CancelActive)
            {
                Ctx->SubIrpDeferredFree = (0 != FreeNow) ? FreeNow : SubIrp;
                FreeNow = 0;
            }
            else if (0 == FreeNow)
            {
                FreeNow = SubIrp;
            }
            KeReleaseSpinLock(&Ctx->CancelLock, Irql);

            FspPassthroughFreeSubIrp(Ctx, FreeNow);
            Ctx->FinalStatus = STATUS_CANCELLED;
            Ctx->FinalInformation = 0;
            if (2 == InterlockedIncrement(&Ctx->CancelDone))
                FspPassthroughCompleteUpperIrp(Ctx);
            *PResult = STATUS_PENDING;
            return TRUE;
        }
    }

    /* 下发异步直通 IRP 至底层物理设备驱动（NTFS / 卷驱动） */
    (VOID)IoCallDriver(Backing->TargetDeviceObject, SubIrp);

    *PResult = STATUS_PENDING;
    return TRUE;
}

BOOLEAN FspPassthroughTryDirectRead(
    PDEVICE_OBJECT FsvolDeviceObject,
    FSP_FILE_NODE *FileNode,
    PFILE_OBJECT FileObject,
    PIRP Irp,
    LARGE_INTEGER ReadOffset,
    ULONG ReadLength,
    NTSTATUS *PResult)
{
    return FspPassthroughTryDirectIo(
        FsvolDeviceObject, FileNode, FileObject, Irp,
        ReadOffset, ReadLength, FALSE, PResult);
}

BOOLEAN FspPassthroughTryDirectWrite(
    PDEVICE_OBJECT FsvolDeviceObject,
    FSP_FILE_NODE *FileNode,
    PFILE_OBJECT FileObject,
    PIRP Irp,
    LARGE_INTEGER WriteOffset,
    ULONG WriteLength,
    NTSTATUS *PResult)
{
    return FspPassthroughTryDirectIo(
        FsvolDeviceObject, FileNode, FileObject, Irp,
        WriteOffset, WriteLength, TRUE, PResult);
}

/* ==================== 控制面 IOCTL 处理 ==================== */

static NTSTATUS FspPassthroughValidateOwnerAndVolume(
    PDEVICE_OBJECT FsvolDeviceObject,
    FSP_FSVOL_DEVICE_EXTENSION **PExt,
    FSP_PASSTHROUGH_VOLUME **PVol)
{
    PAGED_CODE();

    if (0 == FsvolDeviceObject)
        return STATUS_INVALID_DEVICE_REQUEST;

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    if (!Ext->InitDonePassthrough || 0 == Ext->Passthrough)
        return STATUS_INVALID_DEVICE_STATE;

    if (PsGetCurrentProcessId() != Ext->VolumeOwnerProcessId)
        return STATUS_ACCESS_DENIED;

    if (Ext->VolumeDeleted || 0 != ReadAcquire(&Ext->Passthrough->Stopped))
        return STATUS_CANCELLED;

    *PExt = Ext;
    *PVol = Ext->Passthrough;
    return STATUS_SUCCESS;
}

/* 绝不将 UserContext 当裸指针解引用：严格在受锁卷活跃 ContextList 中安全查找并加引用 */
static FSP_FILE_NODE *FspPassthroughFindFileNodeByUserContext(
    PDEVICE_OBJECT FsvolDeviceObject,
    UINT64 UserContext)
{
    PAGED_CODE();

    if (0 == UserContext)
        return 0;

    FSP_FSVOL_DEVICE_EXTENSION *Ext = FspFsvolDeviceExtension(FsvolDeviceObject);
    FSP_FILE_NODE *Found = 0;

    FspFsvolDeviceLockContextTable(FsvolDeviceObject);
    for (PLIST_ENTRY Head = &Ext->ContextList, Entry = Head->Flink;
         Head != Entry;
         Entry = Entry->Flink)
    {
        FSP_FILE_NODE *Node = CONTAINING_RECORD(Entry, FSP_FILE_NODE, ActiveEntry);
        if (Node->UserContext == UserContext &&
            !Node->IsDirectory &&
            0 == Node->MainFileNode &&
            0 < Node->ActiveCount)
        {
            FspFileNodeReference(Node);
            Found = Node;
            break;
        }
    }
    FspFsvolDeviceUnlockContextTable(FsvolDeviceObject);

    return Found;
}

static FSP_PASSTHROUGH_BACKING *FspPassthroughFindBackingLocked(
    FSP_PASSTHROUGH_VOLUME *Vol,
    UINT32 BackingId,
    ULONG *PSlotIndex)
{
    if (FSP_PASSTHROUGH_BACKING_ID_INVALID == BackingId)
        return 0;

    for (ULONG i = 0; i < FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME; i++)
    {
        FSP_PASSTHROUGH_BACKING *B = Vol->Backings[i];
        if (0 != B && B->BackingId == BackingId && 0 == ReadAcquire(&B->Unregistered))
        {
            if (0 != PSlotIndex)
                *PSlotIndex = i;
            return B;
        }
    }
    return 0;
}

static NTSTATUS FspPassthroughIoctlQueryCaps(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(FSP_PASSTHROUGH_CAPS))
        return STATUS_BUFFER_TOO_SMALL;

    FSP_PASSTHROUGH_CAPS Caps;
    RtlZeroMemory(&Caps, sizeof(Caps));
    Caps.Magic = FSP_PASSTHROUGH_MAGIC;
    Caps.Version = FSP_PASSTHROUGH_PROTOCOL_VERSION;
    Caps.Capabilities =
        FSP_PASSTHROUGH_CAP_DIRECT_READ |
        FSP_PASSTHROUGH_CAP_DIRECT_WRITE |
        FSP_PASSTHROUGH_CAP_ZERO_COPY_MDL |
        FSP_PASSTHROUGH_CAP_ASYNC_COMPLETION |
        FSP_PASSTHROUGH_CAP_SELF_LOOP_GUARD |
        FSP_PASSTHROUGH_CAP_AUTO_INVALIDATE;
    Caps.MaxBackingsPerVolume = FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME;
    Caps.MaxExtentsPerFile = FSP_PASSTHROUGH_MAX_EXTENTS_PER_FILE;
    Caps.MaxDirectIoLength = FSP_PASSTHROUGH_MAX_DIRECT_IO_LENGTH;

    RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &Caps, sizeof(Caps));
    Irp->IoStatus.Information = sizeof(Caps);
    return STATUS_SUCCESS;
}

static NTSTATUS FspPassthroughIoctlRegisterBacking(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = 0;
    FSP_PASSTHROUGH_VOLUME *Vol = 0;
    NTSTATUS Status = FspPassthroughValidateOwnerAndVolume(FsvolDeviceObject, &Ext, &Vol);
    if (!NT_SUCCESS(Status))
        return Status;

    if (IrpSp->Parameters.DeviceIoControl.InputBufferLength < sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_IN))
        return STATUS_INVALID_PARAMETER;
    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT))
        return STATUS_BUFFER_TOO_SMALL;

    FSP_PASSTHROUGH_REGISTER_BACKING_IN In;
    RtlCopyMemory(&In, Irp->AssociatedIrp.SystemBuffer, sizeof(In));

    if (0 != In.Reserved0 ||
        0 == In.BackingHandle ||
        0 == In.AccessFlags ||
        0 != (In.AccessFlags & ~FSP_PASSTHROUGH_ACCESS_VALID_MASK))
    {
        return STATUS_INVALID_PARAMETER;
    }

    ACCESS_MASK DesiredAccess = 0;
    if (0 != (In.AccessFlags & FSP_PASSTHROUGH_ACCESS_READ))
        DesiredAccess |= FILE_READ_DATA;
    if (0 != (In.AccessFlags & FSP_PASSTHROUGH_ACCESS_WRITE))
        DesiredAccess |= FILE_WRITE_DATA;

    PFILE_OBJECT BackingFileObject = 0;
    Status = ObReferenceObjectByHandle(
        (HANDLE)(UINT_PTR)In.BackingHandle,
        DesiredAccess,
        *IoFileObjectType,
        Irp->RequestorMode,
        (PVOID *)&BackingFileObject,
        0);
    if (!NT_SUCCESS(Status))
        return Status;

    PDEVICE_OBJECT TargetDevice = IoGetRelatedDeviceObject(BackingFileObject);

    /*
     * PT-01 绝对自环防护：严禁将本卷或任何属于 WinFsp 同驱动（FspDriverObject）的设备/文件
     * 注册为底层 Backing，彻底杜绝内核直通自环死锁与栈溢出！
     */
    if (0 == TargetDevice ||
        1 > TargetDevice->StackSize ||
        BackingFileObject->DeviceObject == FsvolDeviceObject ||
        TargetDevice == FsvolDeviceObject ||
        TargetDevice->DriverObject == FspDriverObject ||
        (0 != BackingFileObject->DeviceObject &&
         BackingFileObject->DeviceObject->DriverObject == FspDriverObject) ||
        (0 != BackingFileObject->Vpb &&
         0 != BackingFileObject->Vpb->DeviceObject &&
         BackingFileObject->Vpb->DeviceObject->DriverObject == FspDriverObject))
    {
        ObDereferenceObject(BackingFileObject);
        return STATUS_INVALID_PARAMETER;
    }

    /* 零拷贝直通需要支持 MDL 传输，拒绝仅支持 DO_BUFFERED_IO 的奇特设备 */
    if (FlagOn(TargetDevice->Flags, DO_BUFFERED_IO))
    {
        ObDereferenceObject(BackingFileObject);
        return STATUS_NOT_SUPPORTED;
    }

    UINT32 SectorSize = TargetDevice->SectorSize;
    if (0 == SectorSize && 0 != BackingFileObject->Vpb && 0 != BackingFileObject->Vpb->RealDevice)
        SectorSize = BackingFileObject->Vpb->RealDevice->SectorSize;
    if (0 == SectorSize && 0 != BackingFileObject->DeviceObject)
        SectorSize = BackingFileObject->DeviceObject->SectorSize;
    if (0 == SectorSize || 0 != (SectorSize & (SectorSize - 1U)))
        SectorSize = 512U;

    FSP_PASSTHROUGH_BACKING *Backing = (FSP_PASSTHROUGH_BACKING *)FspPassthroughAllocNonPaged(sizeof(*Backing));
    if (0 == Backing)
    {
        ObDereferenceObject(BackingFileObject);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(Backing, sizeof(*Backing));
    Backing->RefCount = 1;
    Backing->Unregistered = 0;
    ExInitializeRundownProtection(&Backing->Rundown);
    Backing->AccessFlags = In.AccessFlags;
    Backing->AlignmentRequirement = TargetDevice->AlignmentRequirement;
    Backing->SectorSize = SectorSize;
    Backing->FileObject = BackingFileObject;
    Backing->TargetDeviceObject = TargetDevice;

    FspPassthroughAdminLock(Vol);

    if (Ext->VolumeDeleted || 0 != ReadAcquire(&Vol->Stopped))
    {
        FspPassthroughAdminUnlock(Vol);
        FspPassthroughBackingRelease(Backing);
        return STATUS_CANCELLED;
    }

    ULONG FreeSlot = FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME;
    for (ULONG i = 0; i < FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME; i++)
    {
        if (0 == Vol->Backings[i])
        {
            FreeSlot = i;
            break;
        }
    }

    if (FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME == FreeSlot)
    {
        FspPassthroughAdminUnlock(Vol);
        FspPassthroughBackingRelease(Backing);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* 分配卷内唯一非零单调 BackingId */
    UINT32 CandidateId = Vol->NextBackingId;
    do
    {
        CandidateId++;
        if (FSP_PASSTHROUGH_BACKING_ID_INVALID == CandidateId)
            CandidateId = 1U;
    } while (0 != FspPassthroughFindBackingLocked(Vol, CandidateId, 0));

    Vol->NextBackingId = CandidateId;
    Backing->BackingId = CandidateId;
    Vol->Backings[FreeSlot] = Backing;
    InterlockedIncrement(&Vol->BackingCount);

    /* 在 AdminLock 内完成响应快照，杜绝解锁后并发 UNREGISTER/VolumeStop 释放 Backing 导致 UAF */
    FSP_PASSTHROUGH_REGISTER_BACKING_OUT Out;
    Out.BackingId = CandidateId;
    Out.EffectiveAccessFlags = Backing->AccessFlags;
    Out.AlignmentRequirement = Backing->AlignmentRequirement;
    Out.SectorSize = Backing->SectorSize;

    FspPassthroughAdminUnlock(Vol);

    RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &Out, sizeof(Out));
    Irp->IoStatus.Information = sizeof(Out);
    return STATUS_SUCCESS;
}

static NTSTATUS FspPassthroughIoctlUnregisterBacking(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = 0;
    FSP_PASSTHROUGH_VOLUME *Vol = 0;
    NTSTATUS Status = FspPassthroughValidateOwnerAndVolume(FsvolDeviceObject, &Ext, &Vol);
    if (!NT_SUCCESS(Status))
        return Status;

    if (IrpSp->Parameters.DeviceIoControl.InputBufferLength < sizeof(FSP_PASSTHROUGH_UNREGISTER_BACKING_IN))
        return STATUS_INVALID_PARAMETER;

    FSP_PASSTHROUGH_UNREGISTER_BACKING_IN In;
    RtlCopyMemory(&In, Irp->AssociatedIrp.SystemBuffer, sizeof(In));
    if (0 != In.Reserved0 || FSP_PASSTHROUGH_BACKING_ID_INVALID == In.BackingId)
        return STATUS_INVALID_PARAMETER;

    FspPassthroughAdminLock(Vol);

    ULONG SlotIndex = 0;
    FSP_PASSTHROUGH_BACKING *Backing = FspPassthroughFindBackingLocked(Vol, In.BackingId, &SlotIndex);
    if (0 == Backing)
    {
        FspPassthroughAdminUnlock(Vol);
        return STATUS_NOT_FOUND;
    }

    /* 摘除槽位并置 Unregistered，阻断任何新的 SET_EXTENTS 或直通查询 */
    Vol->Backings[SlotIndex] = 0;
    InterlockedExchange(&Backing->Unregistered, 1);
    InterlockedDecrement(&Vol->BackingCount);

    /* 解绑全卷所有引用此 Backing 的文件 Extent 映射并排空其旧映射上的在途 IRP */
    FspPassthroughClearAllFilesLocked(Vol, Backing);

    FspPassthroughAdminUnlock(Vol);

    /* 等待所有使用该 Backing 的在途直通 IRP 彻底结束，然后释放卷槽位引用 */
    ExWaitForRundownProtectionRelease(&Backing->Rundown);
    FspPassthroughBackingRelease(Backing);

    Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS FspPassthroughIoctlSetExtents(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = 0;
    FSP_PASSTHROUGH_VOLUME *Vol = 0;
    NTSTATUS Status = FspPassthroughValidateOwnerAndVolume(FsvolDeviceObject, &Ext, &Vol);
    if (!NT_SUCCESS(Status))
        return Status;

    ULONG InLen = IrpSp->Parameters.DeviceIoControl.InputBufferLength;
    if (InLen < sizeof(FSP_PASSTHROUGH_SET_EXTENTS_IN))
        return STATUS_INVALID_PARAMETER;

    FSP_PASSTHROUGH_SET_EXTENTS_IN In;
    RtlCopyMemory(&In, Irp->AssociatedIrp.SystemBuffer, sizeof(In));

    if (0 != In.Reserved0 ||
        0 != In.Reserved1 ||
        0 != (In.Flags & ~FSP_PASSTHROUGH_SET_VALID_FLAGS) ||
        In.ExtentCount > FSP_PASSTHROUGH_MAX_EXTENTS_PER_FILE)
    {
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T ExtentsBytes = 0;
    SIZE_T RequiredBytes = 0;
    if (!NT_SUCCESS(RtlSizeTMult(In.ExtentCount, sizeof(FSP_PASSTHROUGH_EXTENT), &ExtentsBytes)) ||
        !NT_SUCCESS(RtlSizeTAdd(sizeof(FSP_PASSTHROUGH_SET_EXTENTS_IN), ExtentsBytes, &RequiredBytes)) ||
        RequiredBytes > InLen)
    {
        return STATUS_INVALID_PARAMETER;
    }

    FSP_FILE_NODE *FileNode = FspPassthroughFindFileNodeByUserContext(FsvolDeviceObject, In.UserContext);
    if (0 == FileNode)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    const FSP_PASSTHROUGH_EXTENT *InputExtents =
        (const FSP_PASSTHROUGH_EXTENT *)((const UINT8 *)Irp->AssociatedIrp.SystemBuffer +
            sizeof(FSP_PASSTHROUGH_SET_EXTENTS_IN));
    BOOLEAN IsAppend = (0 != (In.Flags & FSP_PASSTHROUGH_SET_FLAG_APPEND));
    FSP_PASSTHROUGH_MAP *ExistingMap = 0;

    FspPassthroughAdminLock(Vol);

    if (Ext->VolumeDeleted || 0 != ReadAcquire(&Vol->Stopped))
    {
        Status = STATUS_CANCELLED;
        goto unlock_exit;
    }

    /* REPLACE 且 ExtentCount == 0 等价于原子清空该文件映射 */
    if (!IsAppend && 0 == In.ExtentCount)
    {
        (VOID)FspPassthroughSwapFileNodeMap(Vol, FileNode, 0, 0, FALSE, 0);
        Status = STATUS_SUCCESS;
        goto unlock_exit;
    }

    /* APPEND 且 ExtentCount == 0 为无操作 */
    if (IsAppend && 0 == In.ExtentCount)
    {
        Status = STATUS_SUCCESS;
        goto unlock_exit;
    }

    /* 若 APPEND，在 MapSwapLock 下持引用快照当前映射前缀与 64 位单调代次（仅访问非分页 Np） */
    FSP_FILE_NODE_NONPAGED *Np = FileNode->NonPaged;
    UINT32 PrefixCount = 0;
    UINT64 PrevEnd = 0;
    UINT64 ExpectedGen = 0;
    if (IsAppend && 0 != Np)
    {
        KIRQL Irql;
        KeAcquireSpinLock(&Vol->MapSwapLock, &Irql);
        ExpectedGen = Np->PassthroughGen;
        ExistingMap = (FSP_PASSTHROUGH_MAP *)Np->PassthroughMap;
        if (0 != ExistingMap)
            InterlockedIncrement(&ExistingMap->RefCount);
        KeReleaseSpinLock(&Vol->MapSwapLock, Irql);

        if (0 != ExistingMap)
        {
            PrefixCount = ExistingMap->ExtentCount;
            if (PrefixCount > 0)
                PrevEnd = ExistingMap->Extents[PrefixCount - 1U].EndOffset;
        }
    }

    if (PrefixCount > FSP_PASSTHROUGH_MAX_EXTENTS_PER_FILE ||
        In.ExtentCount > FSP_PASSTHROUGH_MAX_EXTENTS_PER_FILE - PrefixCount)
    {
        Status = STATUS_INVALID_PARAMETER;
        goto unlock_exit;
    }

    UINT32 TotalCount = PrefixCount + In.ExtentCount;
    SIZE_T MapSize = 0;
    SIZE_T EntriesBytes = 0;
    if (!NT_SUCCESS(RtlSizeTMult(TotalCount, sizeof(FSP_PASSTHROUGH_EXTENT_ENTRY), &EntriesBytes)) ||
        !NT_SUCCESS(RtlSizeTAdd(FIELD_OFFSET(FSP_PASSTHROUGH_MAP, Extents), EntriesBytes, &MapSize)))
    {
        Status = STATUS_INTEGER_OVERFLOW;
        goto unlock_exit;
    }

    FSP_PASSTHROUGH_MAP *NewMap = (FSP_PASSTHROUGH_MAP *)FspPassthroughAllocNonPaged(MapSize);
    if (0 == NewMap)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto unlock_exit;
    }

    RtlZeroMemory(NewMap, MapSize);
    NewMap->RefCount = 1;
    NewMap->ExtentCount = TotalCount;
    ExInitializeRundownProtection(&NewMap->IoRundown);

    /* 去重 Backing 引用数组（最多 FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME 项） */
    FSP_PASSTHROUGH_BACKING *UniqueBackings[FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME];
    UINT32 UniqueCount = 0;

    /* 复制前缀（若为 APPEND），并确认前缀引用的 Backing 仍有效 */
    for (UINT32 i = 0; i < PrefixCount; i++)
    {
        const FSP_PASSTHROUGH_EXTENT_ENTRY *Src = &ExistingMap->Extents[i];
        FSP_PASSTHROUGH_BACKING *B = Src->Backing;
        if (0 == B || 0 != ReadAcquire(&B->Unregistered))
        {
            Status = STATUS_INVALID_PARAMETER;
            goto fail_new_map;
        }
        NewMap->Extents[i] = *Src;

        BOOLEAN Seen = FALSE;
        for (UINT32 u = 0; u < UniqueCount; u++)
        {
            if (UniqueBackings[u] == B) { Seen = TRUE; break; }
        }
        if (!Seen)
        {
            if (UniqueCount >= FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME)
            {
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto fail_new_map;
            }
            UniqueBackings[UniqueCount++] = B;
        }
    }

    /* 逐条严格校验新传入的 Extent */
    for (UINT32 i = 0; i < In.ExtentCount; i++)
    {
        const FSP_PASSTHROUGH_EXTENT *InExt = &InputExtents[i];

        if (0 == InExt->Length ||
            0 == InExt->Flags ||
            0 != (InExt->Flags & ~FSP_PASSTHROUGH_EXTENT_VALID_FLAGS))
        {
            Status = STATUS_INVALID_PARAMETER;
            goto fail_new_map;
        }

        if (InExt->Length > (UINT64)MAXLONGLONG ||
            InExt->FileOffset > (UINT64)MAXLONGLONG - InExt->Length ||
            InExt->PhysOffset > (UINT64)MAXLONGLONG - InExt->Length)
        {
            Status = STATUS_INTEGER_OVERFLOW;
            goto fail_new_map;
        }

        if ((PrefixCount + i) > 0 && InExt->FileOffset < PrevEnd)
        {
            Status = STATUS_INVALID_PARAMETER;
            goto fail_new_map;
        }

        FSP_PASSTHROUGH_BACKING *B = FspPassthroughFindBackingLocked(Vol, InExt->BackingId, 0);
        if (0 == B)
        {
            Status = STATUS_INVALID_HANDLE;
            goto fail_new_map;
        }

        if ((0 != (InExt->Flags & FSP_PASSTHROUGH_EXTENT_FLAG_READ) &&
             0 == (B->AccessFlags & FSP_PASSTHROUGH_ACCESS_READ)) ||
            (0 != (InExt->Flags & FSP_PASSTHROUGH_EXTENT_FLAG_WRITE) &&
             0 == (B->AccessFlags & FSP_PASSTHROUGH_ACCESS_WRITE)))
        {
            Status = STATUS_ACCESS_DENIED;
            goto fail_new_map;
        }

        FSP_PASSTHROUGH_EXTENT_ENTRY *Dst = &NewMap->Extents[PrefixCount + i];
        Dst->FileOffset = InExt->FileOffset;
        Dst->Length = InExt->Length;
        Dst->EndOffset = InExt->FileOffset + InExt->Length;
        Dst->PhysOffset = InExt->PhysOffset;
        Dst->BackingId = InExt->BackingId;
        Dst->Flags = InExt->Flags;
        Dst->Backing = B;

        PrevEnd = Dst->EndOffset;

        BOOLEAN Seen = FALSE;
        for (UINT32 u = 0; u < UniqueCount; u++)
        {
            if (UniqueBackings[u] == B) { Seen = TRUE; break; }
        }
        if (!Seen)
        {
            if (UniqueCount >= FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME)
            {
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto fail_new_map;
            }
            UniqueBackings[UniqueCount++] = B;
        }
    }

    NewMap->ReferencedBackings = (FSP_PASSTHROUGH_BACKING **)FspPassthroughAllocNonPaged(
        sizeof(FSP_PASSTHROUGH_BACKING *) * UniqueCount);
    if (0 == NewMap->ReferencedBackings)
    {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail_new_map;
    }

    for (UINT32 u = 0; u < UniqueCount; u++)
    {
        FspPassthroughBackingAddRef(UniqueBackings[u]);
        NewMap->ReferencedBackings[u] = UniqueBackings[u];
    }
    NewMap->BackingRefCount = UniqueCount;

    /* 原子替换并排空旧映射上的在途直通 IRP；若 APPEND 期间发生并发失效则拒绝发布并清理 NewMap */
    if (!FspPassthroughSwapFileNodeMap(Vol, FileNode, NewMap, 0, IsAppend, ExpectedGen))
    {
        FspPassthroughMapRelease(NewMap);
        Status = STATUS_RETRY;
        goto unlock_exit;
    }
    Status = STATUS_SUCCESS;
    goto unlock_exit;

fail_new_map:
    ExFreePoolWithTag(NewMap, FSP_PASSTHROUGH_POOL_TAG);

unlock_exit:
    if (0 != ExistingMap)
        FspPassthroughMapRelease(ExistingMap);
    FspPassthroughAdminUnlock(Vol);
    FspFileNodeDereference(FileNode);
    Irp->IoStatus.Information = 0;
    return Status;
}

static NTSTATUS FspPassthroughIoctlClearExtents(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = 0;
    FSP_PASSTHROUGH_VOLUME *Vol = 0;
    NTSTATUS Status = FspPassthroughValidateOwnerAndVolume(FsvolDeviceObject, &Ext, &Vol);
    if (!NT_SUCCESS(Status))
        return Status;

    if (IrpSp->Parameters.DeviceIoControl.InputBufferLength < sizeof(FSP_PASSTHROUGH_CLEAR_EXTENTS_IN))
        return STATUS_INVALID_PARAMETER;

    FSP_PASSTHROUGH_CLEAR_EXTENTS_IN In;
    RtlCopyMemory(&In, Irp->AssociatedIrp.SystemBuffer, sizeof(In));

    if (0 != In.Reserved0 || 0 != (In.Flags & ~FSP_PASSTHROUGH_CLEAR_VALID_FLAGS))
        return STATUS_INVALID_PARAMETER;

    BOOLEAN ClearAll = (0 != (In.Flags & FSP_PASSTHROUGH_CLEAR_FLAG_ALL_VOLUME));
    if (ClearAll)
    {
        if (0 != In.UserContext)
            return STATUS_INVALID_PARAMETER;

        FspPassthroughAdminLock(Vol);
        FspPassthroughClearAllFilesLocked(Vol, 0);
        FspPassthroughAdminUnlock(Vol);

        Irp->IoStatus.Information = 0;
        return STATUS_SUCCESS;
    }

    FSP_FILE_NODE *FileNode = FspPassthroughFindFileNodeByUserContext(FsvolDeviceObject, In.UserContext);
    if (0 == FileNode)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    FspPassthroughAdminLock(Vol);
    (VOID)FspPassthroughSwapFileNodeMap(Vol, FileNode, 0, 0, FALSE, 0);
    FspPassthroughAdminUnlock(Vol);

    FspFileNodeDereference(FileNode);
    Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS FspPassthroughIoctlGetStats(
    PDEVICE_OBJECT FsvolDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();

    FSP_FSVOL_DEVICE_EXTENSION *Ext = 0;
    FSP_PASSTHROUGH_VOLUME *Vol = 0;
    NTSTATUS Status = FspPassthroughValidateOwnerAndVolume(FsvolDeviceObject, &Ext, &Vol);
    if (!NT_SUCCESS(Status))
        return Status;

    if (IrpSp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(FSP_PASSTHROUGH_STATS))
        return STATUS_BUFFER_TOO_SMALL;

    FSP_PASSTHROUGH_STATS Stats;
    RtlZeroMemory(&Stats, sizeof(Stats));
    Stats.DirectReads = (UINT64)ReadAcquire64(&Vol->DirectReads);
    Stats.DirectWrites = (UINT64)ReadAcquire64(&Vol->DirectWrites);
    Stats.DirectBytesRead = (UINT64)ReadAcquire64(&Vol->DirectBytesRead);
    Stats.DirectBytesWritten = (UINT64)ReadAcquire64(&Vol->DirectBytesWritten);
    Stats.FallbackUnmapped = (UINT64)ReadAcquire64(&Vol->FallbackUnmapped);
    Stats.FallbackUnaligned = (UINT64)ReadAcquire64(&Vol->FallbackUnaligned);
    Stats.FallbackWriteDenied = (UINT64)ReadAcquire64(&Vol->FallbackWriteDenied);
    Stats.IoErrors = (UINT64)ReadAcquire64(&Vol->IoErrors);

    LONG BackingCount = ReadAcquire(&Vol->BackingCount);
    LONG ExtentsMapped = ReadAcquire(&Vol->ExtentsMapped);
    LONG ActiveDirectIrps = ReadAcquire(&Vol->ActiveDirectIrps);
    Stats.BackingCount = (BackingCount > 0) ? (UINT32)BackingCount : 0U;
    Stats.ExtentsMapped = (ExtentsMapped > 0) ? (UINT32)ExtentsMapped : 0U;
    Stats.ActiveDirectIrps = (ActiveDirectIrps > 0) ? (UINT32)ActiveDirectIrps : 0U;

    RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &Stats, sizeof(Stats));
    Irp->IoStatus.Information = sizeof(Stats);
    return STATUS_SUCCESS;
}

NTSTATUS FspPassthroughDeviceControl(
    PDEVICE_OBJECT FsctlDeviceObject,
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(FsctlDeviceObject);

    PDEVICE_OBJECT FsvolDeviceObject = IrpSp->FileObject->FsContext2;
    ULONG IoControlCode = IrpSp->Parameters.DeviceIoControl.IoControlCode;

    switch (IoControlCode)
    {
    case FSP_IOCTL_PASSTHROUGH_QUERY_CAPS:
        return FspPassthroughIoctlQueryCaps(Irp, IrpSp);
    case FSP_IOCTL_PASSTHROUGH_REGISTER_BACKING:
        return FspPassthroughIoctlRegisterBacking(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_PASSTHROUGH_UNREGISTER_BACKING:
        return FspPassthroughIoctlUnregisterBacking(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_PASSTHROUGH_SET_EXTENTS:
        return FspPassthroughIoctlSetExtents(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_PASSTHROUGH_CLEAR_EXTENTS:
        return FspPassthroughIoctlClearExtents(FsvolDeviceObject, Irp, IrpSp);
    case FSP_IOCTL_PASSTHROUGH_GET_STATS:
        return FspPassthroughIoctlGetStats(FsvolDeviceObject, Irp, IrpSp);
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}
