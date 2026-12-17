/**
 * @file tst/fsp_coverage_layout_test.cpp
 *
 * [长期有效] FSP_COV_ENABLE v1 C++17 编译期与运行期 Wire ABI 布局断言测试。
 */

#include <windows.h>
#include <cstdio>
#include <cstddef>
#include <type_traits>
#pragma warning(push)
#pragma warning(disable:4324)
#include <winfsp/fsp_coverage.h>
#pragma warning(pop)

static_assert(FSP_COV_MAGIC == 0x564F4346U, "Magic mismatch");
static_assert(FSP_COV_PROTOCOL_VERSION == 0x00010000U, "Version mismatch");
static_assert(sizeof(FSP_COV_INFO) == 64, "FSP_COV_INFO size != 64");
static_assert(alignof(FSP_COV_INFO) == 8, "FSP_COV_INFO align != 8");
static_assert(offsetof(FSP_COV_INFO, PdbGuid) == 40, "FSP_COV_INFO.PdbGuid offset != 40");
static_assert(offsetof(FSP_COV_INFO, HitPointsSnapshot) == 56, "FSP_COV_INFO.HitPointsSnapshot offset != 56");
static_assert(sizeof(FSP_COV_SNAPSHOT_IN) == 16, "FSP_COV_SNAPSHOT_IN size != 16");
static_assert(sizeof(FSP_COV_SNAPSHOT_OUT_HEADER) == 32, "FSP_COV_SNAPSHOT_OUT_HEADER size != 32");
static_assert(sizeof(FSP_COV_PC_TABLE_IN) == 16, "FSP_COV_PC_TABLE_IN size != 16");
static_assert(sizeof(FSP_COV_PC_TABLE_OUT_HEADER) == 24, "FSP_COV_PC_TABLE_OUT_HEADER size != 24");

static_assert(std::is_standard_layout<FSP_COV_INFO>::value, "FSP_COV_INFO must be standard_layout");
static_assert(std::is_trivially_copyable<FSP_COV_INFO>::value, "FSP_COV_INFO must be trivially_copyable");
static_assert(std::is_standard_layout<FSP_COV_SNAPSHOT_IN>::value, "FSP_COV_SNAPSHOT_IN must be standard_layout");
static_assert(std::is_trivially_copyable<FSP_COV_SNAPSHOT_IN>::value, "FSP_COV_SNAPSHOT_IN must be trivially_copyable");
static_assert(std::is_standard_layout<FSP_COV_SNAPSHOT_OUT_HEADER>::value, "FSP_COV_SNAPSHOT_OUT_HEADER must be standard_layout");
static_assert(std::is_trivially_copyable<FSP_COV_SNAPSHOT_OUT_HEADER>::value, "FSP_COV_SNAPSHOT_OUT_HEADER must be trivially_copyable");
static_assert(std::is_standard_layout<FSP_COV_PC_TABLE_IN>::value, "FSP_COV_PC_TABLE_IN must be standard_layout");
static_assert(std::is_trivially_copyable<FSP_COV_PC_TABLE_IN>::value, "FSP_COV_PC_TABLE_IN must be trivially_copyable");
static_assert(std::is_standard_layout<FSP_COV_PC_TABLE_OUT_HEADER>::value, "FSP_COV_PC_TABLE_OUT_HEADER must be standard_layout");
static_assert(std::is_trivially_copyable<FSP_COV_PC_TABLE_OUT_HEADER>::value, "FSP_COV_PC_TABLE_OUT_HEADER must be trivially_copyable");

int main()
{
    if (FSP_IOCTL_COV_QUERY_INFO == FSP_IOCTL_COV_SNAPSHOT ||
        FSP_IOCTL_COV_QUERY_INFO == FSP_IOCTL_COV_GET_PC_TABLE ||
        FSP_IOCTL_COV_SNAPSHOT == FSP_IOCTL_COV_GET_PC_TABLE)
    {
        std::fprintf(stderr, "C++17 IOCTL codes must be distinct!\n");
        return 1;
    }

    std::printf("FSP_COV v1.0 C++17 layout test PASSED: Info=%zu SnapIn=%zu SnapOutHdr=%zu PcIn=%zu PcOutHdr=%zu\n",
        sizeof(FSP_COV_INFO),
        sizeof(FSP_COV_SNAPSHOT_IN),
        sizeof(FSP_COV_SNAPSHOT_OUT_HEADER),
        sizeof(FSP_COV_PC_TABLE_IN),
        sizeof(FSP_COV_PC_TABLE_OUT_HEADER));
    return 0;
}
