/**
 * @file tst/fsp_ring_layout_test.cpp
 *
 * [长期有效] FSP-Ring v1 C++17 编译期与运行期 Wire ABI 布局断言测试。
 */

#include <windows.h>
#include <cstdio>
#include <cstddef>
#include <type_traits>
#pragma warning(push)
#pragma warning(disable:4324) /* 上游 winfsp/fsctl.h 中既有的 __declspec(align) 提示 */
#include <winfsp/winfsp.h>
#pragma warning(pop)

static_assert(sizeof(FSP_FSCTL_VOLUME_PARAMS_V0) == 456, "VOLUME_PARAMS_V0 size != 456");
static_assert(sizeof(FSP_FSCTL_VOLUME_PARAMS) == 504, "VOLUME_PARAMS size != 504");
static_assert(FSP_RING_PROTOCOL_VERSION == 0x00010003U, "Version mismatch");
static_assert(FSP_RING_MAGIC == 0x52505346U, "Magic mismatch");
static_assert(FSP_RING_MAX_QUEUES == 16U, "MaxQueues != 16");
static_assert(FSP_RING_DEFAULT_QUEUES == 4U, "DefaultQueues != 4");
static_assert(FSP_RING_DEFAULT_PULL_BATCH == 8U, "DefaultPullBatch != 8");
static_assert(FSP_RING_MAX_PULL_BATCH == 8U, "MaxPullBatch != 8");
static_assert(sizeof(FSP_RING_QUEUE_HEADER) == 320, "Header size != 320");
static_assert(alignof(FSP_RING_QUEUE_HEADER) == 64, "Header align != 64");
static_assert(offsetof(FSP_RING_QUEUE_HEADER, Magic) == 0, "CL0 offset != 0");
static_assert(offsetof(FSP_RING_QUEUE_HEADER, SqTail) == 64, "CL1 offset != 64");
static_assert(offsetof(FSP_RING_QUEUE_HEADER, KernelNeedsWakeup) == 68, "KernelNeedsWakeup offset != 68");
static_assert(offsetof(FSP_RING_QUEUE_HEADER, SqHead) == 128, "CL2 offset != 128");
static_assert(offsetof(FSP_RING_QUEUE_HEADER, UserNeedsWakeup) == 132, "UserNeedsWakeup offset != 132");
static_assert(offsetof(FSP_RING_QUEUE_HEADER, CqTail) == 192, "CL3 offset != 192");
static_assert(offsetof(FSP_RING_QUEUE_HEADER, CqHead) == 256, "CL4 offset != 256");
static_assert(FSP_RING_STATS_OFFSET == 384, "Stats offset != 384");
static_assert(sizeof(FSP_RING_SQE) == 128, "SQE size != 128");
static_assert(alignof(FSP_RING_SQE) == 8, "SQE align != 8");
static_assert(sizeof(FSP_RING_CQE) == 128, "CQE size != 128");
static_assert(alignof(FSP_RING_CQE) == 8, "CQE align != 8");
static_assert(sizeof(FSP_FSCTL_FILE_INFO) == 72, "FILE_INFO size != 72");
static_assert(alignof(FSP_FSCTL_FILE_INFO) == 8, "FILE_INFO align != 8");
static_assert(offsetof(FSP_RING_CQE, Op) == 32, "CQE Op offset != 32");
static_assert(sizeof(FSP_RING_STATS) == 256, "STATS size != 256");
static_assert(alignof(FSP_RING_STATS) == 8, "STATS align != 8");
static_assert(sizeof(FSP_RING_CAPS) == 56, "CAPS size != 56");
static_assert(sizeof(FSP_RING_ATTACH_IN) == 32, "ATTACH_IN size != 32");
static_assert(offsetof(FSP_RING_ATTACH_IN, MaxPullBatch) == 28, "ATTACH_IN MaxPullBatch offset != 28");
static_assert(sizeof(FSP_RING_ATTACH_OUT) == 112, "ATTACH_OUT size != 112");
static_assert(offsetof(FSP_RING_ATTACH_OUT, QueueStride) == 24, "ATTACH_OUT QueueStride offset != 24");
static_assert(sizeof(FSP_RING_DOORBELL_IN) == 16, "DOORBELL_IN size != 16");
static_assert(sizeof(FSP_RING_DOORBELL_OUT) == 264, "DOORBELL_OUT size != 264");
static_assert(sizeof(FSP_RING_DETACH_OUT) == 256, "DETACH_OUT size != 256");
static_assert(std::is_standard_layout<FSP_RING_SQE>::value, "SQE must be standard_layout");
static_assert(std::is_standard_layout<FSP_RING_CQE>::value, "CQE must be standard_layout");
static_assert(std::is_trivially_copyable<FSP_RING_SQE>::value, "SQE must be trivially_copyable");
static_assert(std::is_trivially_copyable<FSP_RING_CQE>::value, "CQE must be trivially_copyable");
static_assert(std::is_standard_layout<FSP_RING_STATS>::value, "STATS must be standard_layout");
static_assert(std::is_trivially_copyable<FSP_RING_STATS>::value, "STATS must be trivially_copyable");

int main()
{
    UINT64 reqId = FspRingMakeRequestId(0xBEEFU, 0x07U, 0xCAFE01U, 0x0042U);
    if (FspRingRequestIdEpoch(reqId) != 0xBEEFU ||
        FspRingRequestIdQueue(reqId) != 0x07U ||
        FspRingRequestIdGeneration(reqId) != 0xCAFE01U ||
        FspRingRequestIdSlot(reqId) != 0x0042U)
    {
        std::fprintf(stderr, "C++17 RequestId round-trip failed!\n");
        return 1;
    }

    std::printf("FSP-Ring v1.3 C++17 layout test PASSED: Version=0x%08X Header=%zu SQE=%zu CQE=%zu FileInfo=%zu Stats=%zu AttachIn=%zu\n",
        FSP_RING_PROTOCOL_VERSION,
        sizeof(FSP_RING_QUEUE_HEADER),
        sizeof(FSP_RING_SQE),
        sizeof(FSP_RING_CQE),
        sizeof(FSP_FSCTL_FILE_INFO),
        sizeof(FSP_RING_STATS),
        sizeof(FSP_RING_ATTACH_IN));
    return 0;
}
