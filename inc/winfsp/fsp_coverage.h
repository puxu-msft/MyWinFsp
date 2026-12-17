/**
 * @file winfsp/fsp_coverage.h
 *
 * [长期有效] WinFsp 内核运行期代码覆盖率协议头（仅在 FSP_COV_ENABLE 启用时编译进驱动）。
 * 采用独立私有控制码段 0x890..0x895，与经典 IOCTL、FSP-Ring（0x800）及 Passthrough（0x880）零冲突。
 */

#ifndef WINFSP_FSP_COVERAGE_H_INCLUDED
#define WINFSP_FSP_COVERAGE_H_INCLUDED

#include <stddef.h>
#include <devioctl.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus)
#define FSP_COV_STATIC_ASSERT(e, m)     static_assert(e, m)
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define FSP_COV_STATIC_ASSERT(e, m)     _Static_assert(e, m)
#elif defined(C_ASSERT)
#define FSP_COV_STATIC_ASSERT(e, m)     C_ASSERT(e)
#else
#define FSP_COV_STATIC_ASSERT(e, m)     static_assert(e, m)
#endif

/* 协议魔数与版本号 */
#define FSP_COV_MAGIC                   0x564F4346U /* 'FCOV' (little-endian) */
#define FSP_COV_PROTOCOL_VERSION        0x00010000U /* v1.0 */

/* 覆盖率采集模式 */
#define FSP_COV_MODE_NONE               0U
#define FSP_COV_MODE_COMPILER_EDGE      1U /* MSVC /fsanitize-coverage=edge + trace-pc-guard */
#define FSP_COV_MODE_SEMANTIC_POINTS    2U /* 构建期语义分支点位图回退路线 */

/* 能力标志 */
#define FSP_COV_INFO_FLAG_NONE          0x00000000U
#define FSP_COV_INFO_FLAG_HAS_PDB_GUID  0x00000001U
#define FSP_COV_INFO_FLAG_HAS_PC_TABLE  0x00000002U
#define FSP_COV_INFO_FLAG_SUPPORTS_RESET 0x00000004U

/* 安全上限（1M 覆盖点 = 128 KiB 位图 + 4 MiB PC RVA 表） */
#define FSP_COV_MAX_POINTS              (1024U * 1024U)

/* 独立只读/重置控制码段：0x890..0x895 */
#define FSP_IOCTL_COV_QUERY_INFO        \
    CTL_CODE(0x8000 | ('F' << 8) | 'W', 0x890, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define FSP_IOCTL_COV_SNAPSHOT          \
    CTL_CODE(0x8000 | ('F' << 8) | 'W', 0x891, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define FSP_IOCTL_COV_GET_PC_TABLE      \
    CTL_CODE(0x8000 | ('F' << 8) | 'W', 0x892, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* FSP_IOCTL_COV_SNAPSHOT 标志 */
#define FSP_COV_SNAPSHOT_FLAG_NONE      0x00000000U
#define FSP_COV_SNAPSHOT_FLAG_RESET     0x00000001U
#define FSP_COV_SNAPSHOT_VALID_FLAGS    (FSP_COV_SNAPSHOT_FLAG_RESET)

/* FSP_IOCTL_COV_QUERY_INFO 输出结构（64 B） */
typedef struct _FSP_COV_INFO
{
    UINT32 Magic;                       /* FSP_COV_MAGIC */
    UINT32 ProtocolVersion;             /* FSP_COV_PROTOCOL_VERSION */
    UINT32 Mode;                        /* FSP_COV_MODE_* */
    UINT32 Flags;                       /* FSP_COV_INFO_FLAG_* */
    UINT32 ImageBaseRva;                /* 模块相对 RVA 基址（0 表示所有 RVA 相对 __ImageBase） */
    UINT32 ImageSize;                   /* PE OptionalHeader.SizeOfImage */
    UINT32 TotalPoints;                 /* 总覆盖点 / Guard 数量 */
    UINT32 BitmapBytes;                 /* 位图总字节数，4 字节对齐 */
    UINT32 ModuleTimeDateStamp;         /* PE FileHeader.TimeDateStamp */
    UINT32 PdbAge;                      /* CodeView RSDS Age */
    UINT8  PdbGuid[16];                 /* CodeView RSDS 16 字节 GUID（精确校验 .pdb 来源） */
    UINT64 HitPointsSnapshot;           /* 查询时刻已命中的覆盖点数快照 */
} FSP_COV_INFO;

/* FSP_IOCTL_COV_SNAPSHOT 可选输入结构（16 B；InputBufferLength==0 时视为全 0 默认值） */
typedef struct _FSP_COV_SNAPSHOT_IN
{
    UINT32 Flags;                       /* FSP_COV_SNAPSHOT_FLAG_* */
    UINT32 ByteOffset;                  /* 起始字节偏移（须 4 字节对齐） */
    UINT64 Reserved;                    /* 必须为 0 */
} FSP_COV_SNAPSHOT_IN;

/* FSP_IOCTL_COV_SNAPSHOT 输出头（32 B，紧随 CopiedBytes 字节原始位图数据） */
typedef struct _FSP_COV_SNAPSHOT_OUT_HEADER
{
    UINT32 Magic;                       /* FSP_COV_MAGIC */
    UINT32 ProtocolVersion;             /* FSP_COV_PROTOCOL_VERSION */
    UINT32 TotalPoints;                 /* 总覆盖点数量 */
    UINT32 TotalBitmapBytes;            /* 完整位图总字节数 */
    UINT32 ByteOffset;                  /* 本次拷贝起始偏移 */
    UINT32 CopiedBytes;                 /* 紧随本头部的有效位图字节数 */
    UINT32 HitPointsInChunk;            /* 本次拷贝片段内的 1-bit 命中总数 */
    UINT32 FlagsApplied;                /* 实际生效的标志位 */
} FSP_COV_SNAPSHOT_OUT_HEADER;

/* FSP_IOCTL_COV_GET_PC_TABLE 可选输入结构（16 B；InputBufferLength==0 时视为全 0 默认值） */
typedef struct _FSP_COV_PC_TABLE_IN
{
    UINT32 StartIndex;                  /* 起始 0-based Guard 索引 */
    UINT32 MaxEntries;                  /* 最多返回条数（0 表示填满输出缓冲区） */
    UINT64 Reserved;                    /* 必须为 0 */
} FSP_COV_PC_TABLE_IN;

/* FSP_IOCTL_COV_GET_PC_TABLE 输出头（24 B，紧随 EntryCount 个 UINT32 模块相对 RVA） */
typedef struct _FSP_COV_PC_TABLE_OUT_HEADER
{
    UINT32 Magic;                       /* FSP_COV_MAGIC */
    UINT32 ProtocolVersion;             /* FSP_COV_PROTOCOL_VERSION */
    UINT32 TotalPoints;                 /* 总覆盖点数量 */
    UINT32 StartIndex;                  /* 本次返回起始 0-based 索引 */
    UINT32 EntryCount;                  /* 紧随本头部的 UINT32 RVA 条数 */
    UINT32 Reserved;                    /* 0 */
} FSP_COV_PC_TABLE_OUT_HEADER;

FSP_COV_STATIC_ASSERT(sizeof(FSP_COV_INFO) == 64, "FSP_COV_INFO must be 64 bytes");
FSP_COV_STATIC_ASSERT(sizeof(FSP_COV_SNAPSHOT_IN) == 16, "FSP_COV_SNAPSHOT_IN must be 16 bytes");
FSP_COV_STATIC_ASSERT(sizeof(FSP_COV_SNAPSHOT_OUT_HEADER) == 32, "FSP_COV_SNAPSHOT_OUT_HEADER must be 32 bytes");
FSP_COV_STATIC_ASSERT(sizeof(FSP_COV_PC_TABLE_IN) == 16, "FSP_COV_PC_TABLE_IN must be 16 bytes");
FSP_COV_STATIC_ASSERT(sizeof(FSP_COV_PC_TABLE_OUT_HEADER) == 24, "FSP_COV_PC_TABLE_OUT_HEADER must be 24 bytes");

#ifdef __cplusplus
}
#endif

#endif /* WINFSP_FSP_COVERAGE_H_INCLUDED */
