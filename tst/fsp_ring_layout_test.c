/**
 * @file tst/fsp_ring_layout_test.c
 *
 * [长期有效] FSP-Ring v2 (0x00020000) 及扩展 IOCTL/FSCTL C11 编译期与运行期 Wire ABI 布局断言测试。
 */

#include <windows.h>
#include <stdio.h>
#include <stddef.h>
#pragma warning(push)
#pragma warning(disable:4324) /* 上游 winfsp/fsctl.h 中既有的 __declspec(align) 提示 */
#include <winfsp/winfsp.h>
#pragma warning(pop)

_Static_assert(sizeof(FSP_FSCTL_VOLUME_PARAMS_V0) == 456, "VOLUME_PARAMS_V0 size != 456");
_Static_assert(sizeof(FSP_FSCTL_VOLUME_PARAMS) == 504, "VOLUME_PARAMS size != 504");
_Static_assert(sizeof(FSP_FILE_SYSTEM_INTERFACE) == 64 * sizeof(NTSTATUS (*)()), "INTERFACE entries != 64");
_Static_assert(sizeof(FSP_FSCTL_DUPLICATE_EXTENTS_REQ) == 48, "DUPLICATE_EXTENTS_REQ size != 48");
_Static_assert(sizeof(FSP_FSCTL_SET_SPARSE_REQ) == 8, "SET_SPARSE_REQ size != 8");
_Static_assert(sizeof(FSP_FSCTL_SET_ZERO_DATA_REQ) == 16, "SET_ZERO_DATA_REQ size != 16");
_Static_assert(sizeof(FSP_FSCTL_QUERY_ALLOCATED_RANGES_REQ) == 24, "QUERY_ALLOCATED_RANGES_REQ size != 24");

_Static_assert(FSP_RING_PROTOCOL_VERSION == 0x00020000U, "Version mismatch");
_Static_assert(FSP_RING_MAGIC == 0x52505346U, "Magic mismatch");
_Static_assert(FSP_RING_MAX_QUEUES == 16U, "MaxQueues != 16");
_Static_assert(FSP_RING_DEFAULT_QUEUES == 4U, "DefaultQueues != 4");
_Static_assert(FSP_RING_DEFAULT_PULL_BATCH == 8U, "DefaultPullBatch != 8");
_Static_assert(FSP_RING_MAX_PULL_BATCH == 8U, "MaxPullBatch != 8");
_Static_assert(FSP_RING_AUX_SLOT_SIZE == 69632U, "AuxSlotSize != 68KiB");
_Static_assert(FSP_RING_ZERO_MDL_MAX_SIZE == 16384U, "ZeroMdlMaxSize != 16KiB");
_Static_assert(FSP_RING_ZERO_MDL_MAX_SIZE <= FSP_RING_SMALL_SLOT_SIZE, "ZeroMdlMaxSize > SmallSlotSize");
_Static_assert(sizeof(FSP_RING_QUEUE_HEADER) == 320, "Header size != 320");
_Static_assert(_Alignof(FSP_RING_QUEUE_HEADER) == 64, "Header align != 64");
_Static_assert(offsetof(FSP_RING_QUEUE_HEADER, Magic) == 0, "CL0 offset != 0");
_Static_assert(offsetof(FSP_RING_QUEUE_HEADER, SqTail) == 64, "CL1 offset != 64");
_Static_assert(offsetof(FSP_RING_QUEUE_HEADER, KernelNeedsWakeup) == 68, "KernelNeedsWakeup offset != 68");
_Static_assert(offsetof(FSP_RING_QUEUE_HEADER, SqHead) == 128, "CL2 offset != 128");
_Static_assert(offsetof(FSP_RING_QUEUE_HEADER, UserNeedsWakeup) == 132, "UserNeedsWakeup offset != 132");
_Static_assert(offsetof(FSP_RING_QUEUE_HEADER, CqTail) == 192, "CL3 offset != 192");
_Static_assert(offsetof(FSP_RING_QUEUE_HEADER, CqHead) == 256, "CL4 offset != 256");
_Static_assert(FSP_RING_STATS_OFFSET == 384, "Stats offset != 384");
_Static_assert(sizeof(FSP_RING_SQE) == 128, "SQE size != 128");
_Static_assert(_Alignof(FSP_RING_SQE) == 8, "SQE align != 8");
_Static_assert(offsetof(FSP_RING_SQE, CallerPid) == 32, "SQE CallerPid offset != 32");
_Static_assert(offsetof(FSP_RING_SQE, IoPriorityHint) == 36, "SQE IoPriorityHint offset != 36");
_Static_assert(offsetof(FSP_RING_SQE, Op) == 40, "SQE Op offset != 40");
_Static_assert(offsetof(FSP_RING_SQE, Op.Read.DataOffset) == 64, "SQE Read.DataOffset != 64");
_Static_assert(offsetof(FSP_RING_SQE, Op.Write.ConstrainedIo) == 72, "SQE Write.ConstrainedIo != 72");
_Static_assert(offsetof(FSP_RING_SQE, Op.SetInformation.SizeOrAllocation) == 48, "SQE SetInfo.Size != 48");
_Static_assert(offsetof(FSP_RING_SQE, Op.QueryDirectory.AuxOffset) == 40, "SQE QueryDir.AuxOffset != 40");
_Static_assert(sizeof(FSP_RING_CQE) == 128, "CQE size != 128");
_Static_assert(_Alignof(FSP_RING_CQE) == 8, "CQE align != 8");
_Static_assert(sizeof(FSP_FSCTL_FILE_INFO) == 72, "FILE_INFO size != 72");
_Static_assert(_Alignof(FSP_FSCTL_FILE_INFO) == 8, "FILE_INFO align != 8");
_Static_assert(offsetof(FSP_RING_CQE, Op.Write.FileInfo) == 32, "CQE Write.FileInfo offset != 32");
_Static_assert(offsetof(FSP_RING_CQE, Op.QueryInformation.FileInfo) == 32, "CQE QueryInfo.FileInfo offset != 32");
_Static_assert(offsetof(FSP_RING_CQE, Op.FlushBuffers.FileInfo) == 32, "CQE Flush.FileInfo offset != 32");
_Static_assert(offsetof(FSP_RING_CQE, Op.SetInformation.FileInfo) == 32, "CQE SetInfo.FileInfo offset != 32");
_Static_assert(sizeof(FSP_RING_STATS) == 320, "STATS size != 320");
_Static_assert(_Alignof(FSP_RING_STATS) == 8, "STATS align != 8");
_Static_assert(sizeof(FSP_RING_CAPS) == 72, "CAPS size != 72");
_Static_assert(sizeof(FSP_RING_ATTACH_IN) == 40, "ATTACH_IN size != 40");
_Static_assert(offsetof(FSP_RING_ATTACH_IN, AuxSlotCount) == 32, "ATTACH_IN AuxSlotCount offset != 32");
_Static_assert(sizeof(FSP_RING_ATTACH_OUT) == 128, "ATTACH_OUT size != 128");
_Static_assert(offsetof(FSP_RING_ATTACH_OUT, AuxSlotsOffset) == 88, "ATTACH_OUT AuxSlotsOffset != 88");
_Static_assert(sizeof(FSP_RING_DOORBELL_IN) == 16, "DOORBELL_IN size != 16");
_Static_assert(sizeof(FSP_RING_DOORBELL_OUT) == 328, "DOORBELL_OUT size != 328");
_Static_assert(sizeof(FSP_RING_DETACH_OUT) == 320, "DETACH_OUT size != 320");
_Static_assert(sizeof(FSP_INVALIDATE_FILE_CACHE_IN) == 32, "INVALIDATE_IN size != 32");
_Static_assert(sizeof(FSP_INVALIDATE_FILE_CACHE_OUT) == 16, "INVALIDATE_OUT size != 16");
_Static_assert(sizeof(FSP_VOL_DIAG_SNAPSHOT) == 464, "VOL_DIAG_SNAPSHOT size != 464");
_Static_assert(offsetof(FSP_VOL_DIAG_SNAPSHOT, RingStats) == 144, "VOL_DIAG_SNAPSHOT RingStats != 144");

int main(void)
{
    UINT64 reqId = FspRingMakeRequestId(0x1234U, 0x0BU, 0x56789AU, 0x03BCU);
    if (FspRingRequestIdEpoch(reqId) != 0x1234U ||
        FspRingRequestIdQueue(reqId) != 0x0BU ||
        FspRingRequestIdGeneration(reqId) != 0x56789AU ||
        FspRingRequestIdSlot(reqId) != 0x03BCU)
    {
        fprintf(stderr, "C11 RequestId round-trip failed!\n");
        return 1;
    }

    printf("FSP-Ring v2.0 C11 layout test PASSED: Version=0x%08X Header=%zu SQE=%zu CQE=%zu FileInfo=%zu Stats=%zu AttachIn=%zu AttachOut=%zu DiagSnap=%zu\n",
        FSP_RING_PROTOCOL_VERSION,
        sizeof(FSP_RING_QUEUE_HEADER),
        sizeof(FSP_RING_SQE),
        sizeof(FSP_RING_CQE),
        sizeof(FSP_FSCTL_FILE_INFO),
        sizeof(FSP_RING_STATS),
        sizeof(FSP_RING_ATTACH_IN),
        sizeof(FSP_RING_ATTACH_OUT),
        sizeof(FSP_VOL_DIAG_SNAPSHOT));
    return 0;
}
