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

_Static_assert(FSP_RING_PROTOCOL_VERSION == 0x00010000U, "Version mismatch");
_Static_assert(FSP_RING_MAGIC == 0x52505346U, "Magic mismatch");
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
_Static_assert(sizeof(FSP_RING_STATS) == 120, "STATS size != 120");
_Static_assert(_Alignof(FSP_RING_STATS) == 8, "STATS align != 8");
_Static_assert(sizeof(FSP_RING_CAPS) == 56, "CAPS size != 56");
_Static_assert(sizeof(FSP_RING_ATTACH_IN) == 40, "ATTACH_IN size != 40");
_Static_assert(sizeof(FSP_RING_ATTACH_OUT) == 96, "ATTACH_OUT size != 96");
_Static_assert(sizeof(FSP_RING_DOORBELL_IN) == 8, "DOORBELL_IN size != 8");
_Static_assert(sizeof(FSP_RING_DOORBELL_OUT) == 128, "DOORBELL_OUT size != 128");
_Static_assert(sizeof(FSP_RING_DETACH_OUT) == 120, "DETACH_OUT size != 120");

int main(void)
{
    UINT64 reqId = FspRingMakeRequestId(0x1234U, 0x56789AU, 0x00BCDEU);
    if (FspRingRequestIdEpoch(reqId) != 0x1234U ||
        FspRingRequestIdGeneration(reqId) != 0x56789AU ||
        FspRingRequestIdSlot(reqId) != 0x00BCDEU)
    {
        fprintf(stderr, "C11 RequestId round-trip failed!\n");
        return 1;
    }

    printf("FSP-Ring v1 C11 layout test PASSED: Header=%zu SQE=%zu CQE=%zu FileInfo=%zu Stats=%zu\n",
        sizeof(FSP_RING_QUEUE_HEADER),
        sizeof(FSP_RING_SQE),
        sizeof(FSP_RING_CQE),
        sizeof(FSP_FSCTL_FILE_INFO),
        sizeof(FSP_RING_STATS));
    return 0;
}
