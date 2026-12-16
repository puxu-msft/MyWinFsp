/**
 * @file winfsp/fsp_ring.h
 *
 * [长期有效] FSP-Ring v1 版本化共享内存 SPSC 传输协议头。
 * 仅隶属 WinFsp 域内契约，不依赖或复用任何跨产品 Ring 定义。
 */

#ifndef WINFSP_FSP_RING_H_INCLUDED
#define WINFSP_FSP_RING_H_INCLUDED

#include <stddef.h>
#include <winfsp/fsctl.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus)
#define FSP_RING_STATIC_ASSERT(e, m)    static_assert(e, m)
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define FSP_RING_STATIC_ASSERT(e, m)    _Static_assert(e, m)
#elif defined(C_ASSERT)
#define FSP_RING_STATIC_ASSERT(e, m)    C_ASSERT(e)
#else
#define FSP_RING_STATIC_ASSERT(e, m)    static_assert(e, m)
#endif

/* 协议魔数与版本号 */
#define FSP_RING_MAGIC                  0x52505346U /* 'FSPR' (little-endian) */
#define FSP_RING_PROTOCOL_VERSION       0x00010003U /* v1.3 (Pull Shared SQ + LIFO Hot Worker Wakeup + Per-Worker CQ/Slot) */

/* FSP-Ring v1 控制面 IOCTL（仅用于已创建卷的控制句柄 FileObject->FsContext2） */
#define FSP_IOCTL_RING_QUERY_CAPS       \
    CTL_CODE(0x8000 | ('F' << 8) | 'W', 0x800 + 'R', METHOD_BUFFERED, FILE_ANY_ACCESS)
#define FSP_IOCTL_RING_ATTACH           \
    CTL_CODE(0x8000 | ('F' << 8) | 'W', 0x800 + 'A', METHOD_BUFFERED, FILE_ANY_ACCESS)
#define FSP_IOCTL_RING_DOORBELL         \
    CTL_CODE(0x8000 | ('F' << 8) | 'W', 0x800 + 'D', METHOD_BUFFERED, FILE_ANY_ACCESS)
#define FSP_IOCTL_RING_DETACH           \
    CTL_CODE(0x8000 | ('F' << 8) | 'W', 0x800 + 'X', METHOD_BUFFERED, FILE_ANY_ACCESS)

/* 能力标志位 */
#define FSP_RING_CAP_READ_WRITE_QINFO   0x00000001U
#define FSP_RING_CAP_LARGE_SLOTS        0x00000002U
#define FSP_RING_CAP_EVENT_DOORBELL     0x00000004U
#define FSP_RING_CAP_DIAG_COUNTERS      0x00000008U
#define FSP_RING_CAP_MULTI_QUEUE        0x00000010U
#define FSP_RING_CAP_FASTIO_INLINE      0x00000020U
#define FSP_RING_CAP_PULL_SHARED_SQ     0x00000040U
#define FSP_RING_CAP_LIFO_WAKEUP        0x00000080U
#define FSP_RING_CAP_CONCURRENT_NONCACHED_WRITE 0x00000100U

/* 队列与槽位规格常量 */
#define FSP_RING_CACHELINE_SIZE         64U
#define FSP_RING_PAGE_SIZE              4096U
#define FSP_RING_HEADER_OFFSET          0U
#define FSP_RING_STATS_OFFSET           384U

#define FSP_RING_MIN_QUEUES             1U
#define FSP_RING_MAX_QUEUES             16U
#define FSP_RING_DEFAULT_QUEUES         4U
#define FSP_RING_QUEUE_ALL              0xFFFFFFFFU
#define FSP_RING_MAX_SECTION_SIZE       (128ULL * 1024ULL * 1024ULL)

#define FSP_RING_DEFAULT_PULL_BATCH     8U
#define FSP_RING_MAX_PULL_BATCH         8U

#define FSP_RING_MIN_QUEUE_DEPTH        16U
#define FSP_RING_MAX_QUEUE_DEPTH        1024U
#define FSP_RING_DEFAULT_QUEUE_DEPTH    256U

#define FSP_RING_SMALL_SLOT_SIZE        (64U * 1024U)
#define FSP_RING_LARGE_SLOT_SIZE        (1024U * 1024U)
#define FSP_RING_MAX_PAYLOAD_SIZE       FSP_RING_LARGE_SLOT_SIZE

#define FSP_RING_MIN_SMALL_SLOTS        1U
#define FSP_RING_MAX_SMALL_SLOTS        256U
#define FSP_RING_DEFAULT_SMALL_SLOTS    64U

#define FSP_RING_MIN_LARGE_SLOTS        1U
#define FSP_RING_MAX_LARGE_SLOTS        32U
#define FSP_RING_DEFAULT_LARGE_SLOTS    4U

#define FSP_RING_SLOT_NONE              0xFFFFFFFFU

/* 数据槽种类 */
#define FSP_RING_SLOT_KIND_NONE         0U
#define FSP_RING_SLOT_KIND_SMALL        1U
#define FSP_RING_SLOT_KIND_LARGE        2U

/* 会话状态（KernelState） */
#define FSP_RING_STATE_DETACHED         0L
#define FSP_RING_STATE_ACTIVE           1L
#define FSP_RING_STATE_DRAINING         2L
#define FSP_RING_STATE_FAULTED          3L

/* 用户态状态（UserState） */
#define FSP_RING_USER_INIT              0L
#define FSP_RING_USER_RUNNING           1L
#define FSP_RING_USER_STOPPING          2L

/* SQE 标志位 */
#define FSP_RING_SQE_FLAG_NONE          0x00000000U
#define FSP_RING_SQE_FLAG_PAGING_IO     0x00000001U
#define FSP_RING_SQE_FLAG_WRITE_EOF     0x00000002U
#define FSP_RING_SQE_FLAG_CONSTRAINED   0x00000004U
#define FSP_RING_SQE_FLAG_CONCURRENT_WRITE 0x00000008U /* 本写请求已由内核持共享 FileNode 锁放行（严格覆盖写、不改文件大小） */

/* CQE 标志位 */
#define FSP_RING_CQE_FLAG_NONE          0x00000000U
#define FSP_RING_CQE_FLAG_HAS_FILE_INFO 0x00000001U

/* Doorbell 标志位 */
#define FSP_RING_DOORBELL_FLAG_WAKE          0x00000001U
#define FSP_RING_DOORBELL_FLAG_DRAIN_CQ      0x00000002U
#define FSP_RING_DOORBELL_FLAG_CANCEL_OLDEST 0x00000004U /* 诊断/故障注入：测试发布后单条目取消并等待匹配 CQE 归还槽位 */
#define FSP_RING_DOORBELL_FLAG_BEGIN_DRAIN   0x00000008U /* 优雅停机阶段 1：置 DRAINING、停发布并唤醒用户泵退出，不解除映射 */
#define FSP_RING_DOORBELL_FLAG_WAIT_SQ       0x00000010U /* 排空本工作线程 CQ 后从共享 SQ 批量拉取；仅共享队列确实为空时按 LIFO 休眠等待 */
#define FSP_RING_DOORBELL_FLAG_ALL_QUEUES    0x00000020U /* 作用于全部活跃工作线程（与 WAIT_SQ / PULL_SQ 互斥） */
#define FSP_RING_DOORBELL_FLAG_PULL_SQ       0x00000040U /* 非阻塞从共享 SQ 为本工作线程批量拉取可用 SQE（不进入休眠） */
#define FSP_RING_DOORBELL_VALID_FLAGS        \
    (FSP_RING_DOORBELL_FLAG_WAKE | FSP_RING_DOORBELL_FLAG_DRAIN_CQ | \
     FSP_RING_DOORBELL_FLAG_CANCEL_OLDEST | FSP_RING_DOORBELL_FLAG_BEGIN_DRAIN | \
     FSP_RING_DOORBELL_FLAG_WAIT_SQ | FSP_RING_DOORBELL_FLAG_ALL_QUEUES | \
     FSP_RING_DOORBELL_FLAG_PULL_SQ)

/* RequestId 编码：(Epoch:16 << 48) | (QueueId:8 << 40) | (Generation:24 << 16) | (SlotIndex:16) */
static __inline UINT64 FspRingMakeRequestId(UINT32 Epoch, UINT32 QueueId, UINT32 Generation, UINT32 SlotIndex)
{
    return (((UINT64)(Epoch & 0xFFFFU)) << 48) |
           (((UINT64)(QueueId & 0xFFU)) << 40) |
           (((UINT64)(Generation & 0xFFFFFFU)) << 16) |
           ((UINT64)(SlotIndex & 0xFFFFU));
}

static __inline UINT32 FspRingRequestIdEpoch(UINT64 RequestId)
{
    return (UINT32)((RequestId >> 48) & 0xFFFFU);
}

static __inline UINT32 FspRingRequestIdQueue(UINT64 RequestId)
{
    return (UINT32)((RequestId >> 40) & 0xFFU);
}

static __inline UINT32 FspRingRequestIdGeneration(UINT64 RequestId)
{
    return (UINT32)((RequestId >> 16) & 0xFFFFFFU);
}

static __inline UINT32 FspRingRequestIdSlot(UINT64 RequestId)
{
    return (UINT32)(RequestId & 0xFFFFU);
}

#pragma warning(push)
#pragma warning(disable:4201) /* nameless struct/union */

/**
 * 共享内存环头：严格划分为 5 个独立 64 B Cache Line（共 320 B）以彻底消除内核写与用户写 False Sharing。
 *   CL0 [0x000..0x03F]：静态只读头 + 会话状态
 *   CL1 [0x040..0x07F]：内核写 SqTail + 内核写 KernelNeedsWakeup
 *   CL2 [0x080..0x0BF]：用户写 SqHead + 用户写 UserNeedsWakeup
 *   CL3 [0x0C0..0x0FF]：用户写 CqTail
 *   CL4 [0x100..0x13F]：内核写 CqHead
 */
typedef __declspec(align(64)) struct _FSP_RING_QUEUE_HEADER
{
    /* Cache Line 0 [0x000..0x03F] */
    UINT32 Magic;
    UINT32 Version;
    UINT32 QueueId;
    UINT32 SqCapacity;
    UINT32 SqMask;
    UINT32 CqCapacity;
    UINT32 CqMask;
    UINT32 SmallSlotCount;
    UINT32 SmallSlotSize;
    UINT32 LargeSlotCount;
    UINT32 LargeSlotSize;
    UINT32 Epoch;
    volatile LONG KernelState;
    volatile LONG UserState;
    UINT32 Reserved0[2];

    /* Cache Line 1 [0x040..0x07F] - 内核写 SqTail + KernelNeedsWakeup */
    volatile LONG SqTail;
    volatile LONG KernelNeedsWakeup;
    UINT32 Pad1[14];

    /* Cache Line 2 [0x080..0x0BF] - 用户写 SqHead + UserNeedsWakeup */
    volatile LONG SqHead;
    volatile LONG UserNeedsWakeup;
    UINT32 Pad2[14];

    /* Cache Line 3 [0x0C0..0x0FF] - 用户写 CqTail */
    volatile LONG CqTail;
    UINT32 Pad3[15];

    /* Cache Line 4 [0x100..0x13F] - 内核写 CqHead */
    volatile LONG CqHead;
    UINT32 Pad4[15];
} FSP_RING_QUEUE_HEADER;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_QUEUE_HEADER) == 320,
    "FSP_RING_QUEUE_HEADER must be exactly 320 bytes (5 x 64B cache lines).");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_QUEUE_HEADER, Magic) == 0,
    "CL0 must start at offset 0.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_QUEUE_HEADER, SqTail) == 64,
    "CL1 (SqTail) must start at offset 64.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_QUEUE_HEADER, KernelNeedsWakeup) == 68,
    "KernelNeedsWakeup must reside in CL1 at offset 68.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_QUEUE_HEADER, SqHead) == 128,
    "CL2 (SqHead) must start at offset 128.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_QUEUE_HEADER, UserNeedsWakeup) == 132,
    "UserNeedsWakeup must reside in CL2 at offset 132.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_QUEUE_HEADER, CqTail) == 192,
    "CL3 (CqTail) must start at offset 192.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_QUEUE_HEADER, CqHead) == 256,
    "CL4 (CqHead) must start at offset 256.");
FSP_RING_STATIC_ASSERT(FSP_RING_STATS_OFFSET >= sizeof(FSP_RING_QUEUE_HEADER) &&
    (FSP_RING_STATS_OFFSET % FSP_RING_CACHELINE_SIZE) == 0,
    "FSP_RING_STATS_OFFSET must sit on its own 64B cache line after header.");

/**
 * 可观测统计快照（汇总全部队列，同时保留每队列路由计数 QueueRouted[0..QueueCount-1]）。
 */
typedef struct _FSP_RING_STATS
{
    UINT64 RingRequestsRouted;
    UINT64 ReadRequestsRouted;
    UINT64 WriteRequestsRouted;
    UINT64 QueryInfoRequestsRouted;
    UINT64 RingCompletions;
    UINT64 RingCancelled;
    UINT64 FallbackCount;
    UINT64 DoorbellCalls;
    UINT64 FastIoDoorbellCalls;
    UINT64 SlotExhausted;
    UINT64 StaleCqeDropped;
    UINT64 InvalidCqeDropped;
    UINT64 UserWakeupsSignaled;
    UINT64 KernelWakeupsSignaled;
    UINT64 QueueRouted[FSP_RING_MAX_QUEUES];
    UINT32 ActiveInflight;
    UINT32 SmallSlotsInUse;
    UINT32 LargeSlotsInUse;
    UINT32 QueueCount;
} FSP_RING_STATS;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_STATS) == 256,
    "FSP_RING_STATS must be exactly 256 bytes.");
FSP_RING_STATIC_ASSERT(FSP_RING_STATS_OFFSET + sizeof(FSP_RING_STATS) <= FSP_RING_PAGE_SIZE,
    "FSP_RING_STATS must fit inside Page 0.");

/**
 * 固定宽度 128 B 提交队列项（Kernel -> User）。
 * 2B 窄切仅路由 Read / Write (<= 1 MiB) / QueryInformation。
 */
typedef struct _FSP_RING_SQE
{
    UINT64 RequestId;
    UINT32 Kind;
    UINT32 Flags;
    UINT64 UserContext;
    UINT64 UserContext2;
    union
    {
        struct
        {
            UINT64 Offset;
            UINT32 Length;
            UINT32 Key;
            UINT32 DataSlotId;
            UINT32 DataSlotKind;
            UINT64 DataOffset;
            UINT32 Reserved[16];
        } Read;
        struct
        {
            UINT64 Offset;
            UINT32 Length;
            UINT32 Key;
            UINT32 DataSlotId;
            UINT32 DataSlotKind;
            UINT64 DataOffset;
            UINT32 ConstrainedIo;
            UINT32 Reserved[15];
        } Write;
        struct
        {
            UINT32 Reserved[24];
        } QueryInformation;
        UINT8 Raw[96];
    } Op;
} FSP_RING_SQE;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_SQE) == 128,
    "FSP_RING_SQE must be exactly 128 bytes.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, RequestId) == 0,
    "FSP_RING_SQE::RequestId must be at offset 0.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, Kind) == 8,
    "FSP_RING_SQE::Kind must be at offset 8.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, Flags) == 12,
    "FSP_RING_SQE::Flags must be at offset 12.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, UserContext) == 16,
    "FSP_RING_SQE::UserContext must be at offset 16.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, UserContext2) == 24,
    "FSP_RING_SQE::UserContext2 must be at offset 24.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, Op) == 32,
    "FSP_RING_SQE::Op must be at offset 32.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, Op.Read.DataOffset) == 56,
    "FSP_RING_SQE::Op.Read.DataOffset must be at offset 56.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_SQE, Op.Write.ConstrainedIo) == 64,
    "FSP_RING_SQE::Op.Write.ConstrainedIo must be at offset 64.");

/**
 * 固定宽度 128 B 完成队列项（User -> Kernel）。
 * 内联完整的 72 B FSP_FSCTL_FILE_INFO（8 字节对齐位于偏移 32）。
 */
typedef struct _FSP_RING_CQE
{
    UINT64 RequestId;
    UINT32 Kind;
    UINT32 Flags;
    struct
    {
        UINT32 Information;
        UINT32 Status;
    } IoStatus;
    UINT32 BytesTransferred;
    UINT32 Reserved0;
    union
    {
        struct
        {
            UINT64 Reserved[12];
        } Read;
        struct
        {
            FSP_FSCTL_FILE_INFO FileInfo;
            UINT64 Reserved[3];
        } Write;
        struct
        {
            FSP_FSCTL_FILE_INFO FileInfo;
            UINT64 Reserved[3];
        } QueryInformation;
        UINT8 Raw[96];
    } Op;
} FSP_RING_CQE;

FSP_RING_STATIC_ASSERT(sizeof(FSP_FSCTL_FILE_INFO) == 72,
    "FSP_FSCTL_FILE_INFO must be exactly 72 bytes.");
FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_CQE) == 128,
    "FSP_RING_CQE must be exactly 128 bytes.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, RequestId) == 0,
    "FSP_RING_CQE::RequestId must be at offset 0.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, Kind) == 8,
    "FSP_RING_CQE::Kind must be at offset 8.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, Flags) == 12,
    "FSP_RING_CQE::Flags must be at offset 12.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, IoStatus) == 16,
    "FSP_RING_CQE::IoStatus must be at offset 16.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, BytesTransferred) == 24,
    "FSP_RING_CQE::BytesTransferred must be at offset 24.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, Op) == 32,
    "FSP_RING_CQE::Op must be at offset 32.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, Op.Write.FileInfo) == 32,
    "FSP_RING_CQE::Op.Write.FileInfo must be at offset 32.");
FSP_RING_STATIC_ASSERT(offsetof(FSP_RING_CQE, Op.QueryInformation.FileInfo) == 32,
    "FSP_RING_CQE::Op.QueryInformation.FileInfo must be at offset 32.");

/* FSP_IOCTL_RING_QUERY_CAPS 输出 */
typedef struct _FSP_RING_CAPS
{
    UINT32 Version;
    UINT32 Capabilities;
    UINT32 MaxQueues;
    UINT32 DefaultQueues;
    UINT32 MinQueueDepth;
    UINT32 MaxQueueDepth;
    UINT32 DefaultQueueDepth;
    UINT32 SmallSlotSize;
    UINT32 MaxSmallSlots;
    UINT32 DefaultSmallSlots;
    UINT32 LargeSlotSize;
    UINT32 MaxLargeSlots;
    UINT32 DefaultLargeSlots;
    UINT32 MaxPayloadSize;
} FSP_RING_CAPS;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_CAPS) == 56,
    "FSP_RING_CAPS must be exactly 56 bytes.");

/* FSP_IOCTL_RING_ATTACH 输入（v1.3：内核私有 LIFO 唤醒事件，零用户态事件句柄暴露） */
typedef struct _FSP_RING_ATTACH_IN
{
    UINT32 Version;
    UINT32 Flags;
    UINT32 QueueCount;          /* 0 = 默认工作线程数 (4)，1..FSP_RING_MAX_QUEUES */
    UINT32 SqDepth;             /* 每工作线程私有 SQ 深度 */
    UINT32 CqDepth;             /* 每工作线程私有 CQ 深度 */
    UINT32 SmallSlotCount;      /* 每工作线程 64 KiB 槽数（0 = 默认 64） */
    UINT32 LargeSlotCount;      /* 每工作线程 1 MiB 槽数（0 = 默认 4） */
    UINT32 MaxPullBatch;        /* 单次拉取最大批条数（0 = 默认 8，1..FSP_RING_MAX_PULL_BATCH） */
} FSP_RING_ATTACH_IN;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_ATTACH_IN) == 32,
    "FSP_RING_ATTACH_IN must be exactly 32 bytes.");

/* FSP_IOCTL_RING_ATTACH 输出 */
typedef struct _FSP_RING_ATTACH_OUT
{
    UINT32 Version;
    UINT32 Epoch;
    UINT32 QueueCount;
    UINT32 Reserved0;
    UINT64 SectionSize;
    UINT64 QueueStride;         /* 相邻队列在 Section 内的字节步长（页对齐） */
    UINT64 UserMappingAddress;
    UINT64 HeaderOffset;        /* 相对每队列基址 (q * QueueStride) 的偏移 */
    UINT64 StatsOffset;         /* 相对每队列基址的偏移 */
    UINT64 SqOffset;            /* 相对每队列基址的偏移 */
    UINT64 CqOffset;            /* 相对每队列基址的偏移 */
    UINT64 SmallSlotsOffset;    /* 相对每队列基址的偏移 */
    UINT64 LargeSlotsOffset;    /* 相对每队列基址的偏移 */
    UINT32 SqCapacity;
    UINT32 CqCapacity;
    UINT32 SmallSlotCount;
    UINT32 SmallSlotSize;
    UINT32 LargeSlotCount;
    UINT32 LargeSlotSize;
} FSP_RING_ATTACH_OUT;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_ATTACH_OUT) == 112,
    "FSP_RING_ATTACH_OUT must be exactly 112 bytes.");

/* FSP_IOCTL_RING_DOORBELL 输入 */
typedef struct _FSP_RING_DOORBELL_IN
{
    UINT32 Flags;
    UINT32 QueueId;             /* 目标队列 ID (0..QueueCount-1)，或配合 ALL_QUEUES 传 FSP_RING_QUEUE_ALL */
    UINT32 TimeoutMs;           /* WAIT_SQ 等待超时毫秒（0 = 默认 10000 ms，上限 60000 ms；StopWaitEvent 仍实时立即唤醒） */
    UINT32 Reserved0;
} FSP_RING_DOORBELL_IN;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_DOORBELL_IN) == 16,
    "FSP_RING_DOORBELL_IN must be exactly 16 bytes.");

/* FSP_IOCTL_RING_DOORBELL 输出 */
typedef struct _FSP_RING_DOORBELL_OUT
{
    LONG KernelState;
    UINT32 QueueCount;
    FSP_RING_STATS Stats;
} FSP_RING_DOORBELL_OUT;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_DOORBELL_OUT) == 264,
    "FSP_RING_DOORBELL_OUT must be exactly 264 bytes.");

/* FSP_IOCTL_RING_DETACH 输出 */
typedef struct _FSP_RING_DETACH_OUT
{
    FSP_RING_STATS Stats;
} FSP_RING_DETACH_OUT;

FSP_RING_STATIC_ASSERT(sizeof(FSP_RING_DETACH_OUT) == 256,
    "FSP_RING_DETACH_OUT must be exactly 256 bytes.");

#pragma warning(pop)

#ifdef __cplusplus
}
#endif

#endif /* WINFSP_FSP_RING_H_INCLUDED */
