/**
 * @file tst/fsp_coverage_layout_test.c
 *
 * [长期有效] FSP_COV_ENABLE v1 C11 编译期与运行期 Wire ABI 布局断言测试。
 */

#include <windows.h>
#include <stdio.h>
#include <stddef.h>
#pragma warning(push)
#pragma warning(disable:4324)
#include <winfsp/fsp_coverage.h>
#pragma warning(pop)

_Static_assert(FSP_COV_MAGIC == 0x564F4346U, "Magic mismatch");
_Static_assert(FSP_COV_PROTOCOL_VERSION == 0x00010000U, "Version mismatch");
_Static_assert(FSP_COV_MODE_COMPILER_EDGE == 1U, "CompilerEdge mode mismatch");
_Static_assert(FSP_COV_MODE_SEMANTIC_POINTS == 2U, "SemanticPoints mode mismatch");
_Static_assert(sizeof(FSP_COV_INFO) == 64, "FSP_COV_INFO size != 64");
_Static_assert(_Alignof(FSP_COV_INFO) == 8, "FSP_COV_INFO align != 8");
_Static_assert(offsetof(FSP_COV_INFO, PdbGuid) == 40, "FSP_COV_INFO.PdbGuid offset != 40");
_Static_assert(offsetof(FSP_COV_INFO, HitPointsSnapshot) == 56, "FSP_COV_INFO.HitPointsSnapshot offset != 56");
_Static_assert(sizeof(FSP_COV_SNAPSHOT_IN) == 16, "FSP_COV_SNAPSHOT_IN size != 16");
_Static_assert(sizeof(FSP_COV_SNAPSHOT_OUT_HEADER) == 32, "FSP_COV_SNAPSHOT_OUT_HEADER size != 32");
_Static_assert(sizeof(FSP_COV_PC_TABLE_IN) == 16, "FSP_COV_PC_TABLE_IN size != 16");
_Static_assert(sizeof(FSP_COV_PC_TABLE_OUT_HEADER) == 24, "FSP_COV_PC_TABLE_OUT_HEADER size != 24");

int main(void)
{
    if (FSP_IOCTL_COV_QUERY_INFO == FSP_IOCTL_COV_SNAPSHOT ||
        FSP_IOCTL_COV_QUERY_INFO == FSP_IOCTL_COV_GET_PC_TABLE ||
        FSP_IOCTL_COV_SNAPSHOT == FSP_IOCTL_COV_GET_PC_TABLE)
    {
        fprintf(stderr, "C11 IOCTL codes must be distinct!\n");
        return 1;
    }

    if (METHOD_FROM_CTL_CODE(FSP_IOCTL_COV_QUERY_INFO) != METHOD_BUFFERED ||
        METHOD_FROM_CTL_CODE(FSP_IOCTL_COV_SNAPSHOT) != METHOD_BUFFERED ||
        METHOD_FROM_CTL_CODE(FSP_IOCTL_COV_GET_PC_TABLE) != METHOD_BUFFERED)
    {
        fprintf(stderr, "C11 IOCTL codes must use METHOD_BUFFERED!\n");
        return 1;
    }

    printf("FSP_COV v1.0 C11 layout test PASSED: Info=%zu SnapIn=%zu SnapOutHdr=%zu PcIn=%zu PcOutHdr=%zu\n",
        sizeof(FSP_COV_INFO),
        sizeof(FSP_COV_SNAPSHOT_IN),
        sizeof(FSP_COV_SNAPSHOT_OUT_HEADER),
        sizeof(FSP_COV_PC_TABLE_IN),
        sizeof(FSP_COV_PC_TABLE_OUT_HEADER));
    return 0;
}
