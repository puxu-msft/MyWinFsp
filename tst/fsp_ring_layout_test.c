/**
 * @file tst/fsp_ring_layout_test.c
 *
 * [长期有效] FSP-Ring v1 C11 编译期与运行期 Wire ABI 布局断言测试。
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
_Static_assert(FSP_RING_PROTOCOL_VERSION == 0x00010003U, "Version mismatch");
_Static_assert(FSP_RING_MAGIC == 0x52505346U, "Magic mismatch");
_Static_assert(FSP_RING_MAX_QUEUES == 16U, "MaxQueues != 16");
_Static_assert(FSP_RING_DEFAULT_QUEUES == 4U, "DefaultQueues != 4");
_Static_assert(FSP_RING_DEFAULT_PULL_BATCH == 8U, "DefaultPullBatch != 8");
_Static_assert(FSP_RING_MAX_PULL_BATCH == 8U, "MaxPullBatch != 8");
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
_Static_assert(sizeof(FSP_RING_CQE) == 128, "CQE size != 128");
_Static_assert(_Alignof(FSP_RING_CQE) == 8, "CQE align != 8");
_Static_assert(sizeof(FSP_FSCTL_FILE_INFO) == 72, "FILE_INFO size != 72");
_Static_assert(_Alignof(FSP_FSCTL_FILE_INFO) == 8, "FILE_INFO align != 8");
_Static_assert(offsetof(FSP_RING_CQE, Op.Write.FileInfo) == 32, "CQE Write.FileInfo offset != 32");
_Static_assert(offsetof(FSP_RING_CQE, Op.QueryInformation.FileInfo) == 32, "CQE QueryInfo.FileInfo offset != 32");
_Static_assert(sizeof(FSP_RING_STATS) == 256, "STATS size != 256");
_Static_assert(_Alignof(FSP_RING_STATS) == 8, "STATS align != 8");
_Static_assert(sizeof(FSP_RING_CAPS) == 56, "CAPS size != 56");
_Static_assert(sizeof(FSP_RING_ATTACH_IN) == 32, "ATTACH_IN size != 32");
_Static_assert(offsetof(FSP_RING_ATTACH_IN, MaxPullBatch) == 28, "ATTACH_IN MaxPullBatch offset != 28");
_Static_assert(sizeof(FSP_RING_ATTACH_OUT) == 112, "ATTACH_OUT size != 112");
_Static_assert(offsetof(FSP_RING_ATTACH_OUT, QueueStride) == 24, "ATTACH_OUT QueueStride offset != 24");
_Static_assert(sizeof(FSP_RING_DOORBELL_IN) == 16, "DOORBELL_IN size != 16");
_Static_assert(sizeof(FSP_RING_DOORBELL_OUT) == 264, "DOORBELL_OUT size != 264");
_Static_assert(sizeof(FSP_RING_DETACH_OUT) == 256, "DETACH_OUT size != 256");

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

    printf("FSP-Ring v1.3 C11 layout test PASSED: Version=0x%08X Header=%zu SQE=%zu CQE=%zu FileInfo=%zu Stats=%zu AttachIn=%zu\n",
        FSP_RING_PROTOCOL_VERSION,
        sizeof(FSP_RING_QUEUE_HEADER),
        sizeof(FSP_RING_SQE),
        sizeof(FSP_RING_CQE),
        sizeof(FSP_FSCTL_FILE_INFO),
        sizeof(FSP_RING_STATS),
        sizeof(FSP_RING_ATTACH_IN));
    return 0;
}
