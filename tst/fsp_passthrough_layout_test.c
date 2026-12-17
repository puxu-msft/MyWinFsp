/**
 * @file tst/fsp_passthrough_layout_test.c
 *
 * [长期有效] FSP-Passthrough v1 C11 编译期与运行期 Wire ABI 布局断言测试。
 */

#include <windows.h>
#include <stdio.h>
#include <stddef.h>
#pragma warning(push)
#pragma warning(disable:4324)
#include <winfsp/winfsp.h>
#pragma warning(pop)

_Static_assert(FSP_PASSTHROUGH_MAGIC == 0x54505346U, "Magic mismatch");
_Static_assert(FSP_PASSTHROUGH_PROTOCOL_VERSION == 0x00010000U, "Version mismatch");
_Static_assert(FSP_PASSTHROUGH_MAX_BACKINGS_PER_VOLUME == 64U, "MaxBackings mismatch");
_Static_assert(FSP_PASSTHROUGH_MAX_EXTENTS_PER_FILE == 1024U, "MaxExtents mismatch");
_Static_assert(FSP_PASSTHROUGH_MAX_DIRECT_IO_LENGTH == (16U * 1024U * 1024U), "MaxDirectIoLength mismatch");

_Static_assert(sizeof(FSP_PASSTHROUGH_CAPS) == 32, "CAPS size != 32");
_Static_assert(_Alignof(FSP_PASSTHROUGH_CAPS) == 4, "CAPS align != 4");
_Static_assert(offsetof(FSP_PASSTHROUGH_CAPS, Magic) == 0, "CAPS.Magic offset != 0");
_Static_assert(offsetof(FSP_PASSTHROUGH_CAPS, Version) == 4, "CAPS.Version offset != 4");
_Static_assert(offsetof(FSP_PASSTHROUGH_CAPS, Capabilities) == 8, "CAPS.Capabilities offset != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_CAPS, MaxBackingsPerVolume) == 12, "CAPS.MaxBackingsPerVolume offset != 12");
_Static_assert(offsetof(FSP_PASSTHROUGH_CAPS, MaxExtentsPerFile) == 16, "CAPS.MaxExtentsPerFile offset != 16");
_Static_assert(offsetof(FSP_PASSTHROUGH_CAPS, MaxDirectIoLength) == 20, "CAPS.MaxDirectIoLength offset != 20");

_Static_assert(sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_IN) == 16, "REGISTER_BACKING_IN size != 16");
_Static_assert(_Alignof(FSP_PASSTHROUGH_REGISTER_BACKING_IN) == 8, "REGISTER_BACKING_IN align != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_REGISTER_BACKING_IN, BackingHandle) == 0, "REGISTER_BACKING_IN.BackingHandle offset != 0");
_Static_assert(offsetof(FSP_PASSTHROUGH_REGISTER_BACKING_IN, AccessFlags) == 8, "REGISTER_BACKING_IN.AccessFlags offset != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_REGISTER_BACKING_IN, Reserved0) == 12, "REGISTER_BACKING_IN.Reserved0 offset != 12");

_Static_assert(sizeof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT) == 16, "REGISTER_BACKING_OUT size != 16");
_Static_assert(_Alignof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT) == 4, "REGISTER_BACKING_OUT align != 4");
_Static_assert(offsetof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT, BackingId) == 0, "REGISTER_BACKING_OUT.BackingId offset != 0");
_Static_assert(offsetof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT, EffectiveAccessFlags) == 4, "REGISTER_BACKING_OUT.EffectiveAccessFlags offset != 4");
_Static_assert(offsetof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT, AlignmentRequirement) == 8, "REGISTER_BACKING_OUT.AlignmentRequirement offset != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_REGISTER_BACKING_OUT, SectorSize) == 12, "REGISTER_BACKING_OUT.SectorSize offset != 12");

_Static_assert(sizeof(FSP_PASSTHROUGH_UNREGISTER_BACKING_IN) == 8, "UNREGISTER_BACKING_IN size != 8");
_Static_assert(_Alignof(FSP_PASSTHROUGH_UNREGISTER_BACKING_IN) == 4, "UNREGISTER_BACKING_IN align != 4");

_Static_assert(sizeof(FSP_PASSTHROUGH_EXTENT) == 32, "EXTENT size != 32");
_Static_assert(_Alignof(FSP_PASSTHROUGH_EXTENT) == 8, "EXTENT align != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, FileOffset) == 0, "EXTENT.FileOffset offset != 0");
_Static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, Length) == 8, "EXTENT.Length offset != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, BackingId) == 16, "EXTENT.BackingId offset != 16");
_Static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, Flags) == 20, "EXTENT.Flags offset != 20");
_Static_assert(offsetof(FSP_PASSTHROUGH_EXTENT, PhysOffset) == 24, "EXTENT.PhysOffset offset != 24");

_Static_assert(sizeof(FSP_PASSTHROUGH_SET_EXTENTS_IN) == 24, "SET_EXTENTS_IN size != 24");
_Static_assert(_Alignof(FSP_PASSTHROUGH_SET_EXTENTS_IN) == 8, "SET_EXTENTS_IN align != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_SET_EXTENTS_IN, UserContext) == 0, "SET_EXTENTS_IN.UserContext offset != 0");
_Static_assert(offsetof(FSP_PASSTHROUGH_SET_EXTENTS_IN, Flags) == 8, "SET_EXTENTS_IN.Flags offset != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_SET_EXTENTS_IN, ExtentCount) == 12, "SET_EXTENTS_IN.ExtentCount offset != 12");

_Static_assert(sizeof(FSP_PASSTHROUGH_CLEAR_EXTENTS_IN) == 16, "CLEAR_EXTENTS_IN size != 16");
_Static_assert(_Alignof(FSP_PASSTHROUGH_CLEAR_EXTENTS_IN) == 8, "CLEAR_EXTENTS_IN align != 8");

_Static_assert(sizeof(FSP_PASSTHROUGH_STATS) == 80, "STATS size != 80");
_Static_assert(_Alignof(FSP_PASSTHROUGH_STATS) == 8, "STATS align != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, DirectReads) == 0, "STATS.DirectReads offset != 0");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, DirectWrites) == 8, "STATS.DirectWrites offset != 8");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, DirectBytesRead) == 16, "STATS.DirectBytesRead offset != 16");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, DirectBytesWritten) == 24, "STATS.DirectBytesWritten offset != 24");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, FallbackUnmapped) == 32, "STATS.FallbackUnmapped offset != 32");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, FallbackUnaligned) == 40, "STATS.FallbackUnaligned offset != 40");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, FallbackWriteDenied) == 48, "STATS.FallbackWriteDenied offset != 48");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, IoErrors) == 56, "STATS.IoErrors offset != 56");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, BackingCount) == 64, "STATS.BackingCount offset != 64");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, ExtentsMapped) == 68, "STATS.ExtentsMapped offset != 68");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, ActiveDirectIrps) == 72, "STATS.ActiveDirectIrps offset != 72");
_Static_assert(offsetof(FSP_PASSTHROUGH_STATS, Reserved0) == 76, "STATS.Reserved0 offset != 76");

int main(void)
{
    /* 验证 6 个 IOCTL 控制码互不冲突且落在 0x880..0x88F 独立私有区间 */
    const DWORD codes[6] = {
        FSP_IOCTL_PASSTHROUGH_QUERY_CAPS,
        FSP_IOCTL_PASSTHROUGH_REGISTER_BACKING,
        FSP_IOCTL_PASSTHROUGH_UNREGISTER_BACKING,
        FSP_IOCTL_PASSTHROUGH_SET_EXTENTS,
        FSP_IOCTL_PASSTHROUGH_CLEAR_EXTENTS,
        FSP_IOCTL_PASSTHROUGH_GET_STATS
    };

    for (size_t i = 0; i < 6; i++)
    {
        DWORD fn = (codes[i] >> 2) & 0xFFFU;
        if (fn < 0x880U || fn > 0x88FU || (codes[i] & 3U) != METHOD_BUFFERED)
        {
            fprintf(stderr, "C11 IOCTL code[%zu]=0x%08lX out of expected range/method!\n", i, codes[i]);
            return 1;
        }
        for (size_t j = i + 1; j < 6; j++)
        {
            if (codes[i] == codes[j])
            {
                fprintf(stderr, "C11 duplicate IOCTL code at %zu and %zu!\n", i, j);
                return 1;
            }
        }
    }

    printf("FSP-Passthrough v1 C11 layout test PASSED: Version=0x%08X Caps=%zu RegIn=%zu RegOut=%zu Extent=%zu SetIn=%zu ClearIn=%zu Stats=%zu\n",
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
