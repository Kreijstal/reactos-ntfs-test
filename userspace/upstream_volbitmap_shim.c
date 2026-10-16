/*
 * NtfsWriteVolumeBitmap for drivers that keep the volume bitmap in memory
 * (upstream ReactOS's NTFS: Vcb->ClusterBitmap / BitmapBuffer /
 * BitmapContext, loaded at mount).  attrib.c's FreeClusters calls it to
 * persist the sectors of the bitmap it just changed.
 *
 * The real definition lives in volinfo.c, which is IRP-dispatch code the
 * userspace mock cannot compile yet.  This is a verbatim copy of that
 * function body (upstream commit b941d82f7d7); drop it as soon as volinfo.c
 * builds under the mock.  Weak, so a test may provide its own.
 *
 * Tests that hand-build a DEVICE_EXTENSION without loading the bitmap leave
 * BitmapContext NULL; that is a fixture gap the test must close, and this
 * function does not paper over it.
 */
#include "ntfs_features.h"

#ifdef NTFS_HAS_VOLUME_BITMAP_CACHE

__attribute__((weak))
NTSTATUS
NtfsWriteVolumeBitmap(
    _In_ PDEVICE_EXTENSION DeviceExt,
    _In_ ULONG FirstCluster,
    _In_ ULONG ClusterCount)
{
    ULONG SectorSize = DeviceExt->NtfsInfo.BytesPerSector;
    ULONG Start;
    ULONG End;
    ULONG LengthWritten;

    ASSERT(ClusterCount != 0);

    Start = ROUND_DOWN(FirstCluster / 8, SectorSize);
    End = ROUND_UP((FirstCluster + ClusterCount - 1) / 8 + 1, SectorSize);
    End = min(End, ROUND_UP(DeviceExt->BitmapSize, SectorSize));

    return WriteAttribute(DeviceExt,
                          DeviceExt->BitmapContext,
                          Start,
                          (PUCHAR)DeviceExt->BitmapBuffer + Start,
                          End - Start,
                          &LengthWritten,
                          NULL);
}

#endif /* NTFS_HAS_VOLUME_BITMAP_CACHE */
