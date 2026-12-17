/**
 * @file tst/fsp_passthrough_layout_test.cpp
 *
 * [长期有效] FSP-Passthrough v1 C++17 编译期与运行期 Wire ABI 布局断言测试。
 */

#include <windows.h>
#include <cstdio>
#include <cstddef>
#include <type_traits>
#pragma warning(push)
#pragma warning(disable:4324)
#include <winfsp/winfsp.h>
#pragma warning(pop)

static_assert(FSP_PASSTHROUGH_MAGIC == 0x54505346U, "Magic mismatch");
static_assert(FSP_PASSTHROUGH_PROTOCOL_VERSION == 0x00010000U, "Version mismatch");
static_assert(FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME == 64U, "MaxBackings mismatch");
static_assert(FSP_PASSTHROUGH_MAX_EXTENTS_PER_FILE == 1024U, "MaxExtents mismatch");
static_assert(FSP_PASSTHROUGH_MAX_DIRECT_IO_LENGTH == (16U * 1024U * 1024U), "MaxDirectIoLength mismatch");

static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_CAPS>, "CAPS must be standard layout");
static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_REGISTER_BACKING_IN>, "REGISTER_BACKING_IN must be standard layout");
static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_REGISTER_BACKING_OUT>, "REGISTER_BACKING_OUT must be standard layout");
static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_UNREGISTER_BACKING_IN>, "UNREGISTER_BACKING_IN must be standard layout");
static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_EXTENT>, "EXTENT must be standard layout");
static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_SET_EXTENTS_IN>, "SET_EXTENTS_IN must be standard layout");
static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_CLEAR_EXTENTS_IN>, "CLEAR_EXTENTS_IN must be standard layout");
static_assert(std::is_standard_layout_v<FSP_PASSTHROUGH_STATS>, "STATS must be standard layout");

static_assert(sizeof(FSP_PASSTHROUGH_CAPS) == 32, "CAPS size != 32");
static_assert(alignof(FSP_PASSTHROUGH_CAPS) == 4, "CAPS align != 4");
static_assert(sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_IN) == 16, "REGISTER_BACKING_IN size != 16");
static_assert(alignof(FSP_PASSTHROUGH_REGISTER_BACKING_IN) == 8, "REGISTER_BACKING_IN align != 8");
static_assert(sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT) == 16, "REGISTER_BACKING_OUT size != 16");
static_assert(sizeof(FSP_PASSTHROUGH_UNREGISTER_BACKING_IN) == 8, "UNREGISTER_BACKING_IN size != 8");
static_assert(sizeof(FSP_PASSTHROUGH_EXTENT) == 32, "EXTENT size != 32");
static_assert(alignof(FSP_PASSTHROUGH_EXTENT) == 8, "EXTENT align != 8");
static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, FileOffset) == 0, "EXTENT.FileOffset offset != 0");
static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, Length) == 8, "EXTENT.Length offset != 8");
static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, BackingId) == 16, "EXTENT.BackingId offset != 16");
static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, Flags) == 20, "EXTENT.Flags offset != 20");
static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, PhysOffset) == 24, "EXTENT.PhysOffset offset != 24");
static_assert(sizeof(FSP_PASSTHROUGH_SET_EXTENTS_IN) == 24, "SET_EXTENTS_IN size != 24");
static_assert(alignof(FSP_PASSTHROUGH_SET_EXTENTS_IN) == 8, "SET_EXTENTS_IN align != 8");
static_assert(sizeof(FSP_PASSTHROUGH_CLEAR_EXTENTS_IN) == 16, "CLEAR_EXTENTS_IN size != 16");
static_assert(sizeof(FSP_PASSTHROUGH_STATS) == 80, "STATS size != 80");
static_assert(alignof(FSP_PASSTHROUGH_STATS) == 8, "STATS align != 8");
static_assert(offsetof(FSP_PASSTHROUGH_STATS, BackingCount) == 64, "STATS.BackingCount offset != 64");
static_assert(offsetof(FSP_PASSTHROUGH_STATS, ActiveDirectIrps) == 72, "STATS.ActiveDirectIrps offset != 72");

int main()
{
    constexpr DWORD codes[6] = {
        FSP_IOCTL_PASSTHROUGH_QUERY_CAPS,
        FSP_IOCTL_PASSTHROUGH_REGISTER_BACKING,
        FSP_IOCTL_PASSTHROUGH_UNREGISTER_BACKING,
        FSP_IOCTL_PASSTHROUGH_SET_EXTENTS,
        FSP_IOCTL_PASSTHROUGH_CLEAR_EXTENTS,
        FSP_IOCTL_PASSTHROUGH_GET_STATS
    };

    for (size_t i = 0; i < 6; ++i)
    {
        DWORD fn = (codes[i] >> 2) & 0xFFFU;
        if (fn < 0x880U || fn > 0x88FU || (codes[i] & 3U) != METHOD_BUFFERED)
        {
            std::fprintf(stderr, "C++17 IOCTL code[%zu]=0x%08lX out of expected range/method!\n", i, codes[i]);
            return 1;
        }
        for (size_t j = i + 1; j < 6; ++j)
        {
            if (codes[i] == codes[j])
            {
                std::fprintf(stderr, "C++17 duplicate IOCTL code at %zu and %zu!\n", i, j);
                return 1;
            }
        }
    }

    std::printf("FSP-Passthrough v1 C++17 layout test PASSED: Version=0x%08X Caps=%zu RegIn=%zu RegOut=%zu Extent=%zu SetIn=%zu ClearIn=%zu Stats=%zu\n",
        FSP_PASSTHROUGH_PROTOCOL_VERSION,
        sizeof(FSP_PASSTHROUGH_CAPS),
        sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_IN),
        sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT),
        sizeof(FSP_PASSTHROUGH_EXTENT),
        sizeof(FSP_PASSTHROUGH_SET_EXTENTS_IN),
        sizeof(FSP_PASSTHROUGH_CLEAR_EXTENTS_IN),
        sizeof(FSP_PASSTHROUGH_STATS));
    return 0;
}
