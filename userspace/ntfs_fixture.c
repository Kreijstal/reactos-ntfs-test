/*
 * ntfs_fixture - a formatted, mounted NTFS volume for host tests.
 * See ntfs_fixture.h.
 */
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs_fixture.h"
#include "fakedisk.h"
#include "fixture_chk.h"
#include "lfswrite.h"

/* ------------------------------------------------------------------------
 * Storage: the image file, optionally behind a copy-on-write overlay
 * ------------------------------------------------------------------------ */

/* One disk per process: the blockdev.c entry points take only a device
 * object, and a test mounts one volume at a time. */
static PNTFS_FIXTURE g_Fix;

#define OVERLAY_BLOCK 4096
#define OVERLAY_BUCKETS 4096
typedef struct _OVERLAY_BLOCK_ENTRY
{
    struct _OVERLAY_BLOCK_ENTRY *Next;
    ULONGLONG Block;
    UCHAR Data[OVERLAY_BLOCK];
} OVERLAY_BLOCK_ENTRY;
static OVERLAY_BLOCK_ENTRY *g_Overlay[OVERLAY_BUCKETS];

static OVERLAY_BLOCK_ENTRY *
OverlayFind(ULONGLONG Block, BOOLEAN Create)
{
    OVERLAY_BLOCK_ENTRY *e;
    ULONG h = (ULONG)(Block % OVERLAY_BUCKETS);
    ssize_t r;

    for (e = g_Overlay[h]; e != NULL; e = e->Next)
        if (e->Block == Block)
            return e;
    if (!Create)
        return NULL;
    e = calloc(1, sizeof(*e));
    if (e == NULL)
        abort();
    e->Block = Block;
    r = pread(g_Fix->Fd, e->Data, OVERLAY_BLOCK, (off_t)(Block * OVERLAY_BLOCK));
    if (r < 0)
        memset(e->Data, 0, OVERLAY_BLOCK);
    e->Next = g_Overlay[h];
    g_Overlay[h] = e;
    return e;
}

static VOID
OverlayFree(VOID)
{
    ULONG i;
    for (i = 0; i < OVERLAY_BUCKETS; i++)
    {
        while (g_Overlay[i] != NULL)
        {
            OVERLAY_BLOCK_ENTRY *e = g_Overlay[i];
            g_Overlay[i] = e->Next;
            free(e);
        }
    }
}

static VOID VCacheDirectWrite(LONGLONG Offset, ULONG Length, const UCHAR *Buffer);

/* Partition-relative byte I/O on the image. */
static NTSTATUS
DiskRead(LONGLONG Offset, ULONG Length, PUCHAR Buffer)
{
    ULONGLONG Abs;

    if (g_Fix == NULL || g_Fix->Fd < 0)
        return STATUS_DEVICE_NOT_CONNECTED;
    if (Offset < 0 || (ULONGLONG)Offset + Length > g_Fix->Length)
        return STATUS_INVALID_PARAMETER;
    Abs = g_Fix->PartitionOffset + (ULONGLONG)Offset;
    while (Length != 0)
    {
        ULONG Within = (ULONG)(Abs % OVERLAY_BLOCK);
        ULONG Piece = min(Length, OVERLAY_BLOCK - Within);
        OVERLAY_BLOCK_ENTRY *e = g_Fix->Overlay ? OverlayFind(Abs / OVERLAY_BLOCK, FALSE) : NULL;

        if (e != NULL)
            memcpy(Buffer, e->Data + Within, Piece);
        else if (pread(g_Fix->Fd, Buffer, Piece, (off_t)Abs) != (ssize_t)Piece)
            return STATUS_DEVICE_DATA_ERROR;
        Abs += Piece;
        Buffer += Piece;
        Length -= Piece;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
DiskWrite(LONGLONG Offset, ULONG Length, const UCHAR *Buffer)
{
    ULONGLONG Abs;
    NTSTATUS Status;

    if (g_Fix == NULL || g_Fix->Fd < 0)
        return STATUS_DEVICE_NOT_CONNECTED;
    if (Offset < 0 || (ULONGLONG)Offset + Length > g_Fix->Length)
        return STATUS_INVALID_PARAMETER;
    if (g_Fix->ReadOnlyMedia)
        return STATUS_MEDIA_WRITE_PROTECTED;
    if (g_Fix->IoHook != NULL)
    {
        Status = g_Fix->IoHook(g_Fix->IoHookContext, Offset, Length, Buffer, FALSE);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    VCacheDirectWrite(Offset, Length, Buffer);
    Abs = g_Fix->PartitionOffset + (ULONGLONG)Offset;
    g_Fix->Writes++;
    g_Fix->BytesWritten += Length;
    while (Length != 0)
    {
        ULONG Within = (ULONG)(Abs % OVERLAY_BLOCK);
        ULONG Piece = min(Length, OVERLAY_BLOCK - Within);

        if (g_Fix->Overlay)
            memcpy(OverlayFind(Abs / OVERLAY_BLOCK, TRUE)->Data + Within, Buffer, Piece);
        else if (pwrite(g_Fix->Fd, Buffer, Piece, (off_t)Abs) != (ssize_t)Piece)
            return STATUS_DEVICE_DATA_ERROR;
        Abs += Piece;
        Buffer += Piece;
        Length -= Piece;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
DiskFlush(VOID)
{
    NTSTATUS Status;

    if (g_Fix == NULL || g_Fix->Fd < 0)
        return STATUS_DEVICE_NOT_CONNECTED;
    if (g_Fix->IoHook != NULL)
    {
        Status = g_Fix->IoHook(g_Fix->IoHookContext, 0, 0, NULL, TRUE);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    g_Fix->Flushes++;
    return STATUS_SUCCESS;
}

/* A disk transfer is in whole sectors, as the storage stack requires; the
 * driver's own requests are checked here, not silently rounded. */
static NTSTATUS
CheckTransfer(LONGLONG Offset, ULONG Length)
{
    if ((Offset % g_Fix->SectorSize) != 0 || (Length % g_Fix->SectorSize) != 0)
    {
        fprintf(stderr, "ntfs_fixture: unaligned disk transfer offset %lld length %u "
                "(sector %u)\n", (long long)Offset, Length, g_Fix->SectorSize);
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/* ---- blockdev.c's entry points -------------------------------------- */

NTSTATUS
NtfsReadDisk(IN PDEVICE_OBJECT DeviceObject, IN LONGLONG StartingOffset, IN ULONG Length,
             IN ULONG SectorSize, IN OUT PUCHAR Buffer, IN BOOLEAN Override)
{
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(SectorSize);
    UNREFERENCED_PARAMETER(Override);
    /* blockdev.c reads unaligned ranges through a bounce buffer */
    if ((StartingOffset % g_Fix->SectorSize) != 0 || (Length % g_Fix->SectorSize) != 0)
        return DiskRead(StartingOffset, Length, Buffer);
    Status = CheckTransfer(StartingOffset, Length);
    return NT_SUCCESS(Status) ? DiskRead(StartingOffset, Length, Buffer) : Status;
}

NTSTATUS
NtfsWriteDisk(IN PDEVICE_OBJECT DeviceObject, IN LONGLONG StartingOffset, IN ULONG Length,
              IN ULONG SectorSize, IN const PUCHAR Buffer)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(SectorSize);
    /* blockdev.c's NtfsWriteDisk does read-modify-write of partial sectors */
    return DiskWrite(StartingOffset, Length, Buffer);
}

NTSTATUS
NtfsReadSectors(IN PDEVICE_OBJECT DeviceObject, IN ULONG DiskSector, IN ULONG SectorCount,
                IN ULONG SectorSize, IN OUT PUCHAR Buffer, IN BOOLEAN Override)
{
    return NtfsReadDisk(DeviceObject, (LONGLONG)DiskSector * SectorSize,
                        SectorCount * SectorSize, SectorSize, Buffer, Override);
}

/* ---- the volume stream's cache ---------------------------------------
 *
 * Write-through by default: each cached write is at once the paging write
 * that would carry it to the disk.  With Fixture->WriteBack, pages stay
 * dirty in memory: the oldest are written once more than WriteBackPages
 * are dirty, as the lazy writer would, and a flush of the stream writes
 * those it covers.  A paging write of the stream first puts on the disk the
 * records of the changes it holds, as the driver's does (rw.c).  Direct writes to the device update
 * the pages cached over them. */
#define VCACHE_PAGE 4096
#define VCACHE_BUCKETS 4096
typedef struct _VCACHE_ENTRY
{
    struct _VCACHE_ENTRY *Next;     /* in its bucket */
    struct _VCACHE_ENTRY *DirtyNext, *DirtyPrev;
    ULONGLONG Page;
    BOOLEAN Dirty;
    UCHAR Data[VCACHE_PAGE];
} VCACHE_ENTRY;
static VCACHE_ENTRY *g_VCache[VCACHE_BUCKETS];
static VCACHE_ENTRY g_VDirty;       /* oldest first */
static ULONG g_VDirtyCount;
extern NTSTATUS (*HarnessVolumeCacheFlush)(PSECTION_OBJECT_POINTERS, PLARGE_INTEGER, ULONG, PBOOLEAN);
extern VOID (*HarnessVolumeCachePurge)(PSECTION_OBJECT_POINTERS, PLARGE_INTEGER, ULONG);

static BOOLEAN
VCacheOn(void)
{
    return g_Fix != NULL && g_Fix->WriteBack;
}

static ULONG
VCacheBytes(ULONGLONG Page)
{
    ULONGLONG Start = Page * VCACHE_PAGE;
    return (ULONG)min((ULONGLONG)VCACHE_PAGE, g_Fix->Length - Start);
}

static VCACHE_ENTRY *
VCacheFind(ULONGLONG Page, BOOLEAN Create)
{
    VCACHE_ENTRY *e;
    ULONG h = (ULONG)(Page % VCACHE_BUCKETS);

    for (e = g_VCache[h]; e != NULL; e = e->Next)
        if (e->Page == Page)
            return e;
    if (!Create)
        return NULL;
    e = calloc(1, sizeof(*e));
    if (e == NULL || !NT_SUCCESS(DiskRead(Page * VCACHE_PAGE, VCacheBytes(Page), e->Data)))
        abort();
    e->Page = Page;
    e->Next = g_VCache[h];
    g_VCache[h] = e;
    return e;
}

static VOID
VCacheUnlinkDirty(VCACHE_ENTRY *e)
{
    e->DirtyPrev->DirtyNext = e->DirtyNext;
    e->DirtyNext->DirtyPrev = e->DirtyPrev;
    e->Dirty = FALSE;
    g_VDirtyCount--;
}

/* A paging write of one page: the log first. */
static NTSTATUS
VCacheWriteBack(VCACHE_ENTRY *e)
{
    NTSTATUS Status = STATUS_SUCCESS;
    PDEVICE_EXTENSION Vcb = g_Fix->Vcb;

    if (!e->Dirty)
        return STATUS_SUCCESS;
    if (Vcb != NULL && !(Vcb->Flags & VCB_VOLUME_DISMOUNTED))
        Status = NtfsLfsForceRange(Vcb->LfsWriter, e->Page * VCACHE_PAGE, VCacheBytes(e->Page));
    if (NT_SUCCESS(Status))
        Status = DiskWrite(e->Page * VCACHE_PAGE, VCacheBytes(e->Page), e->Data);
    if (NT_SUCCESS(Status))
        VCacheUnlinkDirty(e);
    return Status;
}

static VOID
VCacheFree(void)
{
    ULONG i;

    for (i = 0; i < VCACHE_BUCKETS; i++)
    {
        while (g_VCache[i] != NULL)
        {
            VCACHE_ENTRY *e = g_VCache[i];
            g_VCache[i] = e->Next;
            free(e);
        }
    }
    g_VDirty.DirtyNext = g_VDirty.DirtyPrev = &g_VDirty;
    g_VDirtyCount = 0;
}

static VOID
VCacheDirectWrite(LONGLONG Offset, ULONG Length, const UCHAR *Buffer)
{
    ULONGLONG Page;

    if (!VCacheOn() || Length == 0)
        return;
    for (Page = Offset / VCACHE_PAGE; Page * VCACHE_PAGE < (ULONGLONG)Offset + Length; Page++)
    {
        VCACHE_ENTRY *e = VCacheFind(Page, FALSE);
        LONGLONG Start = max((LONGLONG)(Page * VCACHE_PAGE), Offset);
        LONGLONG End = min((LONGLONG)(Page * VCACHE_PAGE + VCACHE_PAGE), Offset + (LONGLONG)Length);

        if (e != NULL && e->Data + (Start - Page * VCACHE_PAGE) != Buffer + (Start - Offset))
            memmove(e->Data + (Start - Page * VCACHE_PAGE), Buffer + (Start - Offset), (size_t)(End - Start));
    }
}

static BOOLEAN
VCacheIsVolumeStream(PSECTION_OBJECT_POINTERS SectionObjectPointer)
{
    return VCacheOn() && g_Fix->Vcb != NULL && g_Fix->Vcb->StreamFileObject != NULL &&
           g_Fix->Vcb->StreamFileObject->SectionObjectPointer == SectionObjectPointer;
}

/* CcFlushCache of the volume stream: its dirty pages in the range. */
static NTSTATUS
VCacheFlush(PSECTION_OBJECT_POINTERS SectionObjectPointer, PLARGE_INTEGER FileOffset, ULONG Length,
            PBOOLEAN Handled)
{
    VCACHE_ENTRY *e, *Next;
    LONGLONG Start = FileOffset != NULL ? FileOffset->QuadPart : 0;
    LONGLONG End = (FileOffset != NULL && Length != 0) ? Start + Length : MAXLONGLONG;
    NTSTATUS Status = STATUS_SUCCESS;

    *Handled = VCacheIsVolumeStream(SectionObjectPointer);
    if (!*Handled)
        return STATUS_SUCCESS;
    for (e = g_VDirty.DirtyNext; NT_SUCCESS(Status) && e != &g_VDirty; e = Next)
    {
        Next = e->DirtyNext;
        if ((LONGLONG)(e->Page * VCACHE_PAGE) + VCACHE_PAGE <= Start || (LONGLONG)(e->Page * VCACHE_PAGE) >= End)
            continue;
        Status = VCacheWriteBack(e);
        g_Fix->FlushWrites++;
    }
    return Status;
}

static VOID
VCachePurge(PSECTION_OBJECT_POINTERS SectionObjectPointer, PLARGE_INTEGER FileOffset, ULONG Length)
{
    LONGLONG Start = FileOffset != NULL ? FileOffset->QuadPart : 0;
    LONGLONG End = (FileOffset != NULL && Length != 0) ? Start + Length : MAXLONGLONG;
    ULONG i;

    if (!VCacheIsVolumeStream(SectionObjectPointer))
        return;
    for (i = 0; i < VCACHE_BUCKETS; i++)
    {
        VCACHE_ENTRY **Link = &g_VCache[i];
        while (*Link != NULL)
        {
            VCACHE_ENTRY *e = *Link;
            if ((LONGLONG)(e->Page * VCACHE_PAGE) >= Start && (LONGLONG)(e->Page * VCACHE_PAGE) + VCACHE_PAGE <= End)
            {
                if (e->Dirty)
                    VCacheUnlinkDirty(e);
                *Link = e->Next;
                free(e);
                continue;
            }
            Link = &e->Next;
        }
    }
}

NTSTATUS
NtfsReadDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG StartingOffset, ULONG Length, PUCHAR Buffer)
{
    if (Vcb->Flags & VCB_DEVICE_REMOVED)
        return STATUS_DEVICE_REMOVED;
    if (VCacheOn())
    {
        while (Length != 0)
        {
            ULONGLONG Page = StartingOffset / VCACHE_PAGE;
            ULONG Within = (ULONG)(StartingOffset % VCACHE_PAGE), Piece = min(Length, VCACHE_PAGE - Within);
            VCACHE_ENTRY *e = VCacheFind(Page, FALSE);

            if (e != NULL)
                memcpy(Buffer, e->Data + Within, Piece);
            else if (!NT_SUCCESS(DiskRead(StartingOffset, Piece, Buffer)))
                return STATUS_DEVICE_DATA_ERROR;
            StartingOffset += Piece;
            Buffer += Piece;
            Length -= Piece;
        }
        return STATUS_SUCCESS;
    }
    return DiskRead(StartingOffset, Length, Buffer);
}

NTSTATUS
NtfsWriteDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG StartingOffset, ULONG Length,
                    const PUCHAR Buffer)
{
    NTSTATUS Status;
    const UCHAR *From = Buffer;

    if (Vcb->Flags & VCB_DEVICE_REMOVED)
        return STATUS_DEVICE_REMOVED;
    if (!VCacheOn())
    {
        /* Write-through: the paging write at once, the log first. */
        if (!(Vcb->Flags & VCB_VOLUME_DISMOUNTED))
        {
            Status = NtfsLfsForceRange(Vcb->LfsWriter, StartingOffset, Length);
            if (!NT_SUCCESS(Status))
                return Status;
        }
        return DiskWrite(StartingOffset, Length, Buffer);
    }
    if (StartingOffset < 0 || (ULONGLONG)StartingOffset + Length > g_Fix->Length)
        return STATUS_INVALID_PARAMETER;
    while (Length != 0)
    {
        ULONGLONG Page = StartingOffset / VCACHE_PAGE;
        ULONG Within = (ULONG)(StartingOffset % VCACHE_PAGE), Piece = min(Length, VCACHE_PAGE - Within);
        VCACHE_ENTRY *e = VCacheFind(Page, TRUE);

        memcpy(e->Data + Within, From, Piece);
        if (!e->Dirty)
        {
            e->Dirty = TRUE;
            e->DirtyPrev = g_VDirty.DirtyPrev;
            e->DirtyNext = &g_VDirty;
            g_VDirty.DirtyPrev->DirtyNext = e;
            g_VDirty.DirtyPrev = e;
            g_VDirtyCount++;
        }
        StartingOffset += Piece;
        From += Piece;
        Length -= Piece;
    }
    /* The lazy writer: the oldest dirty pages, down to half the limit. */
    if (g_VDirtyCount > g_Fix->WriteBackPages)
    {
        while (g_VDirtyCount > g_Fix->WriteBackPages / 2)
        {
            Status = VCacheWriteBack(g_VDirty.DirtyNext);
            if (!NT_SUCCESS(Status))
                return Status;
            g_Fix->LazyWrites++;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS
NtfsFlushDevice(IN PDEVICE_OBJECT DeviceObject)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    return DiskFlush();
}

NTSTATUS
NtfsDeviceIoControl(IN PDEVICE_OBJECT DeviceObject, IN ULONG ControlCode,
                    IN PVOID InputBuffer, IN ULONG InputBufferSize,
                    IN OUT PVOID OutputBuffer, IN OUT PULONG OutputBufferSize,
                    IN BOOLEAN Override)
{
    ULONG Size = OutputBufferSize ? *OutputBufferSize : 0;

    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(InputBuffer);
    UNREFERENCED_PARAMETER(InputBufferSize);
    UNREFERENCED_PARAMETER(Override);
    if (g_Fix == NULL)
        return STATUS_DEVICE_NOT_CONNECTED;

    switch (ControlCode)
    {
        case IOCTL_DISK_GET_DRIVE_GEOMETRY:
        {
            PDISK_GEOMETRY g = OutputBuffer;
            if (Size < sizeof(*g))
                return STATUS_BUFFER_TOO_SMALL;
            RtlZeroMemory(g, sizeof(*g));
            g->MediaType = FixedMedia;
            g->TracksPerCylinder = 255;
            g->SectorsPerTrack = 63;
            g->BytesPerSector = g_Fix->SectorSize;
            g->Cylinders.QuadPart = (LONGLONG)((g_Fix->PartitionOffset + g_Fix->Length) /
                                               g_Fix->SectorSize / (255 * 63));
            *OutputBufferSize = sizeof(*g);
            return STATUS_SUCCESS;
        }
        case IOCTL_DISK_GET_LENGTH_INFO:
        {
            PGET_LENGTH_INFORMATION li = OutputBuffer;
            if (Size < sizeof(*li))
                return STATUS_BUFFER_TOO_SMALL;
            li->Length.QuadPart = (LONGLONG)g_Fix->Length;
            *OutputBufferSize = sizeof(*li);
            return STATUS_SUCCESS;
        }
        case IOCTL_DISK_GET_PARTITION_INFO_EX:
        {
            PPARTITION_INFORMATION_EX pi = OutputBuffer;
            if (Size < sizeof(*pi))
                return STATUS_BUFFER_TOO_SMALL;
            RtlZeroMemory(pi, sizeof(*pi));
            pi->PartitionStyle = PARTITION_STYLE_MBR;
            pi->StartingOffset.QuadPart = (LONGLONG)g_Fix->PartitionOffset;
            pi->PartitionLength.QuadPart = (LONGLONG)g_Fix->Length;
            pi->PartitionNumber = 1;
            pi->Mbr.PartitionType = PARTITION_IFS;
            pi->Mbr.BootIndicator = FALSE;
            pi->Mbr.RecognizedPartition = TRUE;
            pi->Mbr.HiddenSectors = (ULONG)(g_Fix->PartitionOffset / g_Fix->SectorSize);
            *OutputBufferSize = sizeof(*pi);
            return STATUS_SUCCESS;
        }
        case IOCTL_DISK_IS_WRITABLE:
            return g_Fix->ReadOnlyMedia ? STATUS_MEDIA_WRITE_PROTECTED : STATUS_SUCCESS;
        default:
            fprintf(stderr, "ntfs_fixture: unexpected storage IOCTL 0x%08x\n", ControlCode);
            return STATUS_INVALID_DEVICE_REQUEST;
    }
}

/* ------------------------------------------------------------------------
 * Image setup
 * ------------------------------------------------------------------------ */

int
NtfsFixtureFormat(const char *Path, ULONGLONG Bytes, ULONG SectorSize,
                  ULONG ClusterSize, const WCHAR *Label)
{
    int Fd, Ret;

    Fd = open(Path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (Fd < 0)
    {
        perror(Path);
        return -1;
    }
    if (ftruncate(Fd, (off_t)Bytes) != 0)
    {
        perror("ftruncate");
        close(Fd);
        return -1;
    }
    Ret = FakeDiskFormatFile(Fd, 0, Bytes, SectorSize, ClusterSize, (const uint16_t *)Label);
    close(Fd);
    return Ret;
}

NTSTATUS
NtfsFixtureAttach(PNTFS_FIXTURE Fixture, const char *Path, ULONGLONG PartitionOffset,
                  ULONGLONG Length, ULONG SectorSize, BOOLEAN ReadOnlyMedia, BOOLEAN Overlay)
{
    struct stat st;

    if (g_Fix != NULL)
        return STATUS_DEVICE_BUSY;
    RtlZeroMemory(Fixture, sizeof(*Fixture));
    Fixture->Fd = open(Path, (ReadOnlyMedia || Overlay) ? O_RDONLY : O_RDWR);
    if (Fixture->Fd < 0)
    {
        perror(Path);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (fstat(Fixture->Fd, &st) != 0)
        return STATUS_UNSUCCESSFUL;
    Fixture->PartitionOffset = PartitionOffset;
    Fixture->Length = Length ? Length : (ULONGLONG)st.st_size - PartitionOffset;
    Fixture->SectorSize = SectorSize ? SectorSize : 512;
    Fixture->ReadOnlyMedia = ReadOnlyMedia;
    Fixture->Overlay = Overlay;

    Fixture->Vpb = calloc(1, sizeof(VPB));
    Fixture->StorageDevice = calloc(1, sizeof(DEVICE_OBJECT));
    if (Fixture->Vpb == NULL || Fixture->StorageDevice == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Fixture->Vpb->Type = IO_TYPE_VPB;
    Fixture->Vpb->Size = sizeof(VPB);
    Fixture->Vpb->RealDevice = Fixture->StorageDevice;
    Fixture->StorageDevice->Type = IO_TYPE_DEVICE;
    Fixture->StorageDevice->Size = sizeof(DEVICE_OBJECT);
    Fixture->StorageDevice->DeviceType = FILE_DEVICE_DISK;
    Fixture->StorageDevice->Vpb = Fixture->Vpb;
    Fixture->StorageDevice->StackSize = 1;
    Fixture->StorageDevice->SectorSize = (USHORT)Fixture->SectorSize;
    Fixture->StorageDevice->Characteristics = 0;
    g_Fix = Fixture;
    g_VDirty.DirtyNext = g_VDirty.DirtyPrev = &g_VDirty;
    g_VDirtyCount = 0;
    HarnessVolumeCacheFlush = VCacheFlush;
    HarnessVolumeCachePurge = VCachePurge;
    return STATUS_SUCCESS;
}

VOID
NtfsFixtureDetach(PNTFS_FIXTURE Fixture)
{
    if (g_Fix != Fixture)
        return;
    if (Fixture->Fd >= 0)
    {
        if (!Fixture->Overlay && !Fixture->ReadOnlyMedia)
            fsync(Fixture->Fd);
        close(Fixture->Fd);
    }
    Fixture->Fd = -1;
    OverlayFree();
    VCacheFree();
    g_Fix = NULL;
}

NTSTATUS
NtfsFixtureGrowPartition(PNTFS_FIXTURE Fixture, ULONGLONG NewLength)
{
    if (Fixture->Overlay || Fixture->ReadOnlyMedia || NewLength < Fixture->Length)
        return STATUS_INVALID_PARAMETER;
    if (ftruncate(Fixture->Fd, (off_t)(Fixture->PartitionOffset + NewLength)) != 0)
        return STATUS_DISK_FULL;
    Fixture->Length = NewLength;
    return STATUS_SUCCESS;
}

HANDLE
NtfsFixtureHandle(PFILE_OBJECT FileObject)
{
    return IoHandleForFixture(FileObject);
}

NTSTATUS
NtfsFixtureReadRaw(PNTFS_FIXTURE Fixture, LONGLONG Offset, PVOID Buffer, ULONG Length)
{
    UNREFERENCED_PARAMETER(Fixture);
    return DiskRead(Offset, Length, Buffer);
}

NTSTATUS
NtfsFixtureWriteRaw(PNTFS_FIXTURE Fixture, LONGLONG Offset, const VOID *Buffer, ULONG Length)
{
    NTFS_FIXTURE_IO_HOOK Hook = Fixture->IoHook;
    NTSTATUS Status;

    Fixture->IoHook = NULL;   /* the test's own setup write is not driver I/O */
    Status = DiskWrite(Offset, Length, Buffer);
    Fixture->IoHook = Hook;
    return Status;
}

/* ------------------------------------------------------------------------
 * Driver and IRPs
 * ------------------------------------------------------------------------ */

extern NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath);

static DRIVER_OBJECT g_NtfsDriver;
static BOOLEAN g_DriverLoaded;
static BOOLEAN g_WriteSupport;

/* Read by the kernel mock's registry functions: the value DriverEntry asks
 * for under the service key. */
BOOLEAN NtfsFixtureRegistryWriteSupport(VOID) { return g_WriteSupport; }

NTSTATUS
NtfsFixtureLoadDriver(BOOLEAN EnableWriteSupport)
{
    static WCHAR Service[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\Ntfs";
    UNICODE_STRING RegistryPath;
    NTSTATUS Status;

    if (g_DriverLoaded)
        return (EnableWriteSupport == g_WriteSupport) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    g_WriteSupport = EnableWriteSupport;
    RtlZeroMemory(&g_NtfsDriver, sizeof(g_NtfsDriver));
    g_NtfsDriver.Type = IO_TYPE_DRIVER;
    g_NtfsDriver.Size = sizeof(DRIVER_OBJECT);
    RtlInitUnicodeString(&RegistryPath, Service);
    Status = DriverEntry(&g_NtfsDriver, &RegistryPath);
    if (NT_SUCCESS(Status))
        g_DriverLoaded = TRUE;
    return Status;
}

static PIRP
AllocIrp(PFILE_OBJECT FileObject, UCHAR Major, UCHAR Minor)
{
    PIRP Irp = IoAllocateIrp(2, FALSE);
    PIO_STACK_LOCATION Stack;

    if (Irp == NULL)
        abort();
    Irp->RequestorMode = KernelMode;
    Irp->Tail.Overlay.Thread = PsGetCurrentThread();
    Irp->Tail.Overlay.OriginalFileObject = FileObject;
    Irp->Flags = IRP_SYNCHRONOUS_API;
    IoSetNextIrpStackLocation(Irp);
    Stack = IoGetCurrentIrpStackLocation(Irp);
    Stack->MajorFunction = Major;
    Stack->MinorFunction = Minor;
    Stack->FileObject = FileObject;
    if (g_Fix != NULL && g_Fix->CaseSensitive &&
        (Major == IRP_MJ_CREATE || Major == IRP_MJ_SET_INFORMATION))
        Stack->Flags |= SL_CASE_SENSITIVE;
    return Irp;
}

/* Sends Irp to Device and returns its final status.  The NTFS driver
 * completes every request of this fixture synchronously: a request posted
 * to a worker runs to completion in ExQueueWorkItem (kernel mock). */
static NTSTATUS
Send(PDEVICE_OBJECT Device, PIRP Irp, PULONG_PTR Information)
{
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;

    Stack->DeviceObject = Device;
    Irp->IoStatus.Status = STATUS_INTERNAL_ERROR;
    Irp->IoStatus.Information = 0;
    Status = g_NtfsDriver.MajorFunction[Stack->MajorFunction](Device, Irp);
    if (Status == STATUS_PENDING || !IoIrpCompleted(Irp))
    {
        fprintf(stderr, "ntfs_fixture: major %u minor %u returned 0x%08x and left the "
                "IRP %s\n", Stack->MajorFunction, Stack->MinorFunction, (unsigned)Status,
                IoIrpCompleted(Irp) ? "completed" : "pending");
        abort();
    }
    if (Status != Irp->IoStatus.Status)
    {
        fprintf(stderr, "ntfs_fixture: major %u returned 0x%08x but completed with 0x%08x\n",
                Stack->MajorFunction, (unsigned)Status, (unsigned)Irp->IoStatus.Status);
        abort();
    }
    if (Information)
        *Information = Irp->IoStatus.Information;
    HarnessForgetIrp(Irp);
    IoFreeIrp(Irp);
    return Status;
}

static PDEVICE_OBJECT
VolumeDevice(PFILE_OBJECT FileObject)
{
    if (FileObject != NULL && FileObject->Vpb != NULL && FileObject->Vpb->DeviceObject != NULL)
        return FileObject->Vpb->DeviceObject;
    return g_Fix->VolumeDevice;
}

NTSTATUS
NtfsFixtureMount(PNTFS_FIXTURE Fixture)
{
    PIRP Irp;
    PIO_STACK_LOCATION Stack;
    NTSTATUS Status;

    if (!g_DriverLoaded)
    {
        Status = NtfsFixtureLoadDriver(TRUE);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    Irp = AllocIrp(NULL, IRP_MJ_FILE_SYSTEM_CONTROL, IRP_MN_MOUNT_VOLUME);
    Stack = IoGetCurrentIrpStackLocation(Irp);
    Stack->Parameters.MountVolume.Vpb = Fixture->Vpb;
    Stack->Parameters.MountVolume.DeviceObject = Fixture->StorageDevice;
    Status = Send(NtfsGlobalData->DeviceObject, Irp, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    if (!(Fixture->Vpb->Flags & VPB_MOUNTED) || Fixture->Vpb->DeviceObject == NULL)
    {
        fprintf(stderr, "ntfs_fixture: mount succeeded but the VPB is not mounted\n");
        return STATUS_UNRECOGNIZED_VOLUME;
    }
    Fixture->VolumeDevice = Fixture->Vpb->DeviceObject;
    Fixture->Vcb = Fixture->VolumeDevice->DeviceExtension;
    return STATUS_SUCCESS;
}

static NTSTATUS
CreateCommon(PNTFS_FIXTURE Fixture, PFILE_OBJECT Related, const VOID *Name, USHORT NameBytes,
             ACCESS_MASK DesiredAccess, ULONG FileAttributes, ULONG ShareAccess,
             ULONG Disposition, ULONG Options, UCHAR StackFlags, PFILE_OBJECT *FileObjectOut,
             PULONG_PTR Information)
{
    PFILE_OBJECT FileObject;
    PIRP Irp;
    PIO_STACK_LOCATION Stack;
    PACCESS_STATE AccessState;
    IO_SECURITY_CONTEXT *SecurityContext;
    NTSTATUS Status;

    *FileObjectOut = NULL;
    FileObject = IoCreateFileObjectForFixture(Fixture->StorageDevice, Fixture->Vpb, Related);
    FileObject->FileName.Buffer = ExAllocatePoolWithTag(PagedPool, NameBytes + sizeof(WCHAR), 'xifN');
    memcpy(FileObject->FileName.Buffer, Name, NameBytes);
    FileObject->FileName.Buffer[NameBytes / sizeof(WCHAR)] = 0;
    FileObject->FileName.Length = NameBytes;
    FileObject->FileName.MaximumLength = NameBytes + sizeof(WCHAR);
    if (Options & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT))
        FileObject->Flags |= FO_SYNCHRONOUS_IO;
    if (Options & FILE_NO_INTERMEDIATE_BUFFERING)
        FileObject->Flags |= FO_NO_INTERMEDIATE_BUFFERING;
    if (Options & FILE_WRITE_THROUGH)
        FileObject->Flags |= FO_WRITE_THROUGH;
    FileObject->ReadAccess = (DesiredAccess & (FILE_READ_DATA | FILE_EXECUTE)) != 0;
    FileObject->WriteAccess = (DesiredAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    FileObject->DeleteAccess = (DesiredAccess & DELETE) != 0;
    FileObject->SharedRead = (ShareAccess & FILE_SHARE_READ) != 0;
    FileObject->SharedWrite = (ShareAccess & FILE_SHARE_WRITE) != 0;
    FileObject->SharedDelete = (ShareAccess & FILE_SHARE_DELETE) != 0;

    AccessState = SeCreateAccessStateForFixture(DesiredAccess);
    SecurityContext = calloc(1, sizeof(*SecurityContext));
    SecurityContext->AccessState = AccessState;
    SecurityContext->DesiredAccess = DesiredAccess;

    Irp = AllocIrp(FileObject, IRP_MJ_CREATE, 0);
    Irp->Flags |= IRP_CREATE_OPERATION;
    Stack = IoGetCurrentIrpStackLocation(Irp);
    Stack->Parameters.Create.SecurityContext = SecurityContext;
    Stack->Parameters.Create.Options = (Disposition << 24) | (Options & FILE_VALID_OPTION_FLAGS);
    Stack->Parameters.Create.FileAttributes = (USHORT)FileAttributes;
    Stack->Parameters.Create.ShareAccess = (USHORT)ShareAccess;
    Stack->Parameters.Create.EaLength = 0;
    Stack->Flags = StackFlags;

    Status = Send(VolumeDevice(Related), Irp, Information);
    SeDeleteAccessStateForFixture(AccessState);
    free(SecurityContext);
    if (!NT_SUCCESS(Status) || Status == STATUS_REPARSE)
    {
        /* No file object: a reparse goes back to the object manager. */
        *FileObjectOut = NULL;
        IoDeleteFileObjectForFixture(FileObject);
        return Status;
    }
    /* The object manager owns it now, and the caller holds its handle. */
    IoOpenedFileObjectForFixture(FileObject);
    *FileObjectOut = FileObject;
    return Status;
}

NTSTATUS
NtfsFixtureCreate(PNTFS_FIXTURE Fixture, PFILE_OBJECT Related, PCWSTR Path,
                  ACCESS_MASK DesiredAccess, ULONG FileAttributes, ULONG ShareAccess,
                  ULONG Disposition, ULONG Options, PFILE_OBJECT *FileObject,
                  PULONG_PTR Information)
{
    size_t n = 0;

    while (Path[n])
        n++;
    return CreateCommon(Fixture, Related, Path, (USHORT)(n * sizeof(WCHAR)), DesiredAccess,
                        FileAttributes, ShareAccess, Disposition, Options, 0, FileObject, Information);
}

NTSTATUS
NtfsFixtureOpenById(PNTFS_FIXTURE Fixture, PFILE_OBJECT Volume, ULONGLONG FileReference,
                    ACCESS_MASK DesiredAccess, PFILE_OBJECT *FileObject)
{
    return CreateCommon(Fixture, Volume, &FileReference, sizeof(FileReference), DesiredAccess, 0,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                        FILE_OPEN_BY_FILE_ID | FILE_SYNCHRONOUS_IO_NONALERT, 0, FileObject, NULL);
}

NTSTATUS
NtfsFixtureOpen(PNTFS_FIXTURE Fixture, PCWSTR Path, ULONG Options, PFILE_OBJECT *FileObject)
{
    return NtfsFixtureCreate(Fixture, NULL, Path, FILE_ALL_ACCESS, 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             FILE_OPEN, Options | FILE_SYNCHRONOUS_IO_NONALERT,
                             FileObject, NULL);
}

NTSTATUS
NtfsFixtureCreateFile(PNTFS_FIXTURE Fixture, PCWSTR Path, ULONG Options, PFILE_OBJECT *FileObject)
{
    return NtfsFixtureCreate(Fixture, NULL, Path, FILE_ALL_ACCESS, FILE_ATTRIBUTE_NORMAL,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             FILE_CREATE, Options | FILE_SYNCHRONOUS_IO_NONALERT,
                             FileObject, NULL);
}

NTSTATUS
NtfsFixtureClose(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject)
{
    PDEVICE_OBJECT Device = VolumeDevice(FileObject);
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Fixture);
    Status = Send(Device, AllocIrp(FileObject, IRP_MJ_CLEANUP, 0), NULL);
    FileObject->Flags |= FO_CLEANUP_COMPLETE;
    if (!NT_SUCCESS(Status))
        fprintf(stderr, "ntfs_fixture: cleanup failed 0x%08x\n", (unsigned)Status);
    /* The handle's reference; IRP_MJ_CLOSE follows when the last one goes
     * (the driver may still hold its own, as Cc and Mm do in the kernel). */
    IoDereferenceFileObjectForFixture(FileObject);
    return Status;
}

NTSTATUS
NtfsFixtureFlush(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject)
{
    UNREFERENCED_PARAMETER(Fixture);
    return Send(VolumeDevice(FileObject), AllocIrp(FileObject, IRP_MJ_FLUSH_BUFFERS, 0), NULL);
}

NTSTATUS
NtfsFixtureQueryInformation(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                            FILE_INFORMATION_CLASS Class, PVOID Buffer, ULONG Length,
                            PULONG_PTR Returned)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_QUERY_INFORMATION, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.QueryFile.FileInformationClass = Class;
    Stack->Parameters.QueryFile.Length = Length;
    Irp->AssociatedIrp.SystemBuffer = Buffer;
    return Send(VolumeDevice(FileObject), Irp, Returned);
}

/* As NtSetInformationFile.  A rename or link to a full path has the I/O
 * manager open the target's parent first (IopOpenLinkOrRenameTarget,
 * IO_OPEN_TARGET_DIRECTORY) and pass it in Parameters.SetFile.FileObject;
 * a simple name goes to the driver without one.  ReplaceIfExists then comes
 * from the buffer. */
NTSTATUS
NtfsFixtureSetInformation(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                          FILE_INFORMATION_CLASS Class, PVOID Buffer, ULONG Length,
                          PFILE_OBJECT TargetFileObject, BOOLEAN ReplaceIfExists)
{
    PIRP Irp;
    PIO_STACK_LOCATION Stack;
    PFILE_OBJECT Opened = NULL;
    NTSTATUS Status;

    if (TargetFileObject == NULL &&
        (Class == FileRenameInformation || Class == FileLinkInformation) &&
        Length >= FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName))
    {
        PFILE_RENAME_INFORMATION Rename = Buffer;
        FILE_BASIC_INFORMATION Basic;
        ULONG_PTR Info = 0;

        ReplaceIfExists = Rename->ReplaceIfExists;
        if (Rename->FileNameLength != 0 && !(Rename->FileNameLength & 1) &&
            Length - FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName) >= Rename->FileNameLength &&
            Rename->FileName[0] == L'\\')
        {
            if (Rename->RootDirectory != NULL)
            {
                fprintf(stderr, "ntfs_fixture: a rename relative to a handle is not modelled\n");
                abort();
            }
            Status = NtfsFixtureQueryInformation(Fixture, FileObject, FileBasicInformation, &Basic,
                                                 sizeof(Basic), NULL);
            if (!NT_SUCCESS(Status))
                return Status;
            Status = CreateCommon(Fixture, NULL, Rename->FileName, (USHORT)Rename->FileNameLength,
                                  ((Basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ?
                                   FILE_ADD_SUBDIRECTORY : FILE_WRITE_DATA) | SYNCHRONIZE,
                                  0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                  FILE_OPEN_FOR_BACKUP_INTENT, SL_OPEN_TARGET_DIRECTORY, &Opened, &Info);
            if (!NT_SUCCESS(Status))
                return Status;
            if (Class == FileLinkInformation && !ReplaceIfExists && Info == FILE_EXISTS)
            {
                NtfsFixtureClose(Fixture, Opened);
                return STATUS_OBJECT_NAME_COLLISION;
            }
            TargetFileObject = Opened;
        }
    }

    Irp = AllocIrp(FileObject, IRP_MJ_SET_INFORMATION, 0);
    Stack = IoGetCurrentIrpStackLocation(Irp);
    Stack->Parameters.SetFile.FileInformationClass = Class;
    Stack->Parameters.SetFile.Length = Length;
    Stack->Parameters.SetFile.FileObject = TargetFileObject;
    Stack->Parameters.SetFile.ReplaceIfExists = ReplaceIfExists;
    Irp->AssociatedIrp.SystemBuffer = Buffer;
    Status = Send(VolumeDevice(FileObject), Irp, NULL);
    if (Opened != NULL)
        NtfsFixtureClose(Fixture, Opened);
    return Status;
}

NTSTATUS
NtfsFixtureFsctl(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, ULONG Code, PVOID In,
                 ULONG InLength, PVOID Out, ULONG OutLength, PULONG_PTR Returned)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_FILE_SYSTEM_CONTROL, IRP_MN_USER_FS_REQUEST);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PVOID System = NULL;
    PMDL Mdl = NULL;
    ULONG_PTR Info = 0;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.FileSystemControl.FsControlCode = Code;
    Stack->Parameters.FileSystemControl.InputBufferLength = InLength;
    Stack->Parameters.FileSystemControl.OutputBufferLength = OutLength;

    switch (METHOD_FROM_CTL_CODE(Code))
    {
        case METHOD_BUFFERED:
            /* One system buffer, input copied in, output copied back over
             * the caller's buffer at completion.  UserBuffer is the caller's
             * buffer, as the I/O manager sets it; the system buffer is pool,
             * not zeroed (filled with a pattern here). */
            System = malloc(max(InLength, OutLength) + 1);
            memset(System, 0xA5, max(InLength, OutLength) + 1);
            if (In)
                memcpy(System, In, InLength);
            Irp->AssociatedIrp.SystemBuffer = System;
            Irp->UserBuffer = Out;
            break;
        case METHOD_IN_DIRECT:
        case METHOD_OUT_DIRECT:
            if (InLength)
            {
                System = calloc(1, InLength);
                memcpy(System, In, InLength);
                Irp->AssociatedIrp.SystemBuffer = System;
            }
            if (Out && OutLength)
            {
                Mdl = IoAllocateMdl(Out, OutLength, FALSE, FALSE, Irp);
                MmBuildMdlForNonPagedPool(Mdl);
            }
            break;
        case METHOD_NEITHER:
            Stack->Parameters.FileSystemControl.Type3InputBuffer = In;
            Irp->UserBuffer = Out;
            break;
    }

    Status = Send(VolumeDevice(FileObject), Irp, &Info);
    if (METHOD_FROM_CTL_CODE(Code) == METHOD_BUFFERED && Out && (NT_SUCCESS(Status) ||
        Status == STATUS_BUFFER_OVERFLOW))
        memcpy(Out, System, min((ULONG_PTR)OutLength, Info));
    if (Mdl)
        IoFreeMdl(Mdl);
    free(System);
    if (Returned)
        *Returned = Info;
    return Status;
}

static NTSTATUS
ReadWrite(PFILE_OBJECT FileObject, UCHAR Major, LONGLONG Offset, PVOID Buffer, ULONG Length,
          BOOLEAN NonCached, PULONG_PTR Done)
{
    PIRP Irp = AllocIrp(FileObject, Major, IRP_MN_NORMAL);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PMDL Mdl;
    NTSTATUS Status;

    if (NonCached)
        Irp->Flags |= IRP_NOCACHE;
    if (Major == IRP_MJ_READ)
    {
        Stack->Parameters.Read.Length = Length;
        Stack->Parameters.Read.ByteOffset.QuadPart = Offset;
    }
    else
    {
        Stack->Parameters.Write.Length = Length;
        Stack->Parameters.Write.ByteOffset.QuadPart = Offset;
    }
    Irp->UserBuffer = Buffer;
    /* NTFS's volume device is DO_DIRECT_IO: the I/O manager describes the
     * caller's buffer with an MDL. */
    Mdl = IoAllocateMdl(Buffer, Length, FALSE, FALSE, Irp);
    MmBuildMdlForNonPagedPool(Mdl);
    Status = Send(VolumeDevice(FileObject), Irp, Done);
    IoFreeMdl(Mdl);
    return Status;
}

NTSTATUS
NtfsFixtureRead(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, LONGLONG Offset, PVOID Buffer,
                ULONG Length, BOOLEAN NonCached, PULONG_PTR Done)
{
    UNREFERENCED_PARAMETER(Fixture);
    return ReadWrite(FileObject, IRP_MJ_READ, Offset, Buffer, Length, NonCached, Done);
}

NTSTATUS
NtfsFixtureWrite(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, LONGLONG Offset,
                 const VOID *Buffer, ULONG Length, BOOLEAN NonCached, PULONG_PTR Done)
{
    UNREFERENCED_PARAMETER(Fixture);
    return ReadWrite(FileObject, IRP_MJ_WRITE, Offset, (PVOID)Buffer, Length, NonCached, Done);
}

NTSTATUS
NtfsFixtureQueryDirectory(PNTFS_FIXTURE Fixture, PFILE_OBJECT Directory,
                          FILE_INFORMATION_CLASS Class, PCWSTR Pattern, BOOLEAN Restart,
                          BOOLEAN Single, PVOID Buffer, ULONG Length, PULONG_PTR Returned)
{
    PIRP Irp = AllocIrp(Directory, IRP_MJ_DIRECTORY_CONTROL, IRP_MN_QUERY_DIRECTORY);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    UNICODE_STRING Name;
    PMDL Mdl;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Fixture);
    if (Pattern)
        RtlInitUnicodeString(&Name, Pattern);
    Stack->Parameters.QueryDirectory.Length = Length;
    Stack->Parameters.QueryDirectory.FileName = Pattern ? &Name : NULL;
    Stack->Parameters.QueryDirectory.FileInformationClass = Class;
    Stack->Parameters.QueryDirectory.FileIndex = 0;
    Stack->Flags = (Restart ? SL_RESTART_SCAN : 0) | (Single ? SL_RETURN_SINGLE_ENTRY : 0);
    Irp->UserBuffer = Buffer;
    Mdl = IoAllocateMdl(Buffer, Length, FALSE, FALSE, Irp);
    MmBuildMdlForNonPagedPool(Mdl);
    Status = Send(VolumeDevice(Directory), Irp, Returned);
    IoFreeMdl(Mdl);
    return Status;
}

NTSTATUS
NtfsFixtureQueryVolume(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, FS_INFORMATION_CLASS Class,
                       PVOID Buffer, ULONG Length, PULONG_PTR Returned)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_QUERY_VOLUME_INFORMATION, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.QueryVolume.FsInformationClass = Class;
    Stack->Parameters.QueryVolume.Length = Length;
    Irp->AssociatedIrp.SystemBuffer = Buffer;
    return Send(VolumeDevice(FileObject), Irp, Returned);
}

/* As NtQueryEaFile: the output goes through a system buffer, an MDL or
 * the caller's buffer as the volume device's DO_*_IO flags ask. */
NTSTATUS
NtfsFixtureQueryEa(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer, ULONG Length,
                   PVOID EaList, ULONG EaListLength, BOOLEAN Restart, PULONG_PTR Returned)
{
    PDEVICE_OBJECT Device = VolumeDevice(FileObject);
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_QUERY_EA, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PVOID System = NULL;
    PMDL Mdl = NULL;
    ULONG_PTR Info = 0;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.QueryEa.Length = Length;
    Stack->Parameters.QueryEa.EaList = EaList;
    Stack->Parameters.QueryEa.EaListLength = EaListLength;
    Stack->Parameters.QueryEa.EaIndex = 0;
    Stack->Flags = Restart ? SL_RESTART_SCAN : 0;
    Irp->UserBuffer = Buffer;
    if ((Device->Flags & DO_BUFFERED_IO) && Length)
    {
        System = malloc(Length);
        memset(System, 0xA5, Length);
        Irp->AssociatedIrp.SystemBuffer = System;
    }
    else if ((Device->Flags & DO_DIRECT_IO) && Length)
    {
        Mdl = IoAllocateMdl(Buffer, Length, FALSE, FALSE, Irp);
        MmBuildMdlForNonPagedPool(Mdl);
    }
    Status = Send(Device, Irp, &Info);
    if (System != NULL)
    {
        if (!NT_ERROR(Status))
            memcpy(Buffer, System, Info < Length ? Info : Length);
        free(System);
    }
    if (Mdl != NULL)
        IoFreeMdl(Mdl);
    if (Returned != NULL)
        *Returned = Info;
    return Status;
}

/* As NtSetEaFile: the list is always handed over in a system buffer. */
NTSTATUS
NtfsFixtureSetEa(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer, ULONG Length)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_SET_EA, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PVOID System = malloc(Length ? Length : 1);
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Fixture);
    memcpy(System, Buffer, Length);
    Stack->Parameters.SetEa.Length = Length;
    Irp->UserBuffer = Buffer;
    Irp->AssociatedIrp.SystemBuffer = System;
    Status = Send(VolumeDevice(FileObject), Irp, NULL);
    free(System);
    return Status;
}

NTSTATUS
NtfsFixtureQuerySecurity(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                         SECURITY_INFORMATION Information, PVOID Buffer, ULONG Length,
                         PULONG_PTR Returned)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_QUERY_SECURITY, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.QuerySecurity.SecurityInformation = Information;
    Stack->Parameters.QuerySecurity.Length = Length;
    Irp->UserBuffer = Buffer;
    Status = Send(VolumeDevice(FileObject), Irp, Returned);
    /* As NtQuerySecurityObject (IopGetSetSecurityObject): the needed length
     * comes back with the normalized status. */
    return Status == STATUS_BUFFER_OVERFLOW ? STATUS_BUFFER_TOO_SMALL : Status;
}

NTSTATUS
NtfsFixtureSetSecurity(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                       SECURITY_INFORMATION Information, PSECURITY_DESCRIPTOR Descriptor)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_SET_SECURITY, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.SetSecurity.SecurityInformation = Information;
    Stack->Parameters.SetSecurity.SecurityDescriptor = Descriptor;
    return Send(VolumeDevice(FileObject), Irp, NULL);
}

NTSTATUS
NtfsFixtureQueryQuota(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer, ULONG Length,
                      PVOID SidList, ULONG SidListLength, PSID StartSid, BOOLEAN Restart,
                      BOOLEAN Single, PULONG_PTR Returned)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_QUERY_QUOTA, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PMDL Mdl;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.QueryQuota.Length = Length;
    Stack->Parameters.QueryQuota.SidList = SidList;
    Stack->Parameters.QueryQuota.SidListLength = SidListLength;
    Stack->Parameters.QueryQuota.StartSid = StartSid;
    Stack->Flags = (Restart ? SL_RESTART_SCAN : 0) | (Single ? SL_RETURN_SINGLE_ENTRY : 0);
    Irp->UserBuffer = Buffer;
    Mdl = IoAllocateMdl(Buffer, Length, FALSE, FALSE, Irp);
    MmBuildMdlForNonPagedPool(Mdl);
    Status = Send(VolumeDevice(FileObject), Irp, Returned);
    IoFreeMdl(Mdl);
    return Status;
}

NTSTATUS
NtfsFixtureSetQuota(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer, ULONG Length)
{
    PIRP Irp = AllocIrp(FileObject, IRP_MJ_SET_QUOTA, 0);
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);

    UNREFERENCED_PARAMETER(Fixture);
    Stack->Parameters.SetQuota.Length = Length;
    Irp->AssociatedIrp.SystemBuffer = Buffer;
    return Send(VolumeDevice(FileObject), Irp, NULL);
}

NTSTATUS
NtfsFixtureDismount(PNTFS_FIXTURE Fixture)
{
    PFILE_OBJECT Volume;
    NTSTATUS Status;

    Status = NtfsFixtureCreate(Fixture, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                               0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                               FILE_SYNCHRONOUS_IO_NONALERT, &Volume, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(Fixture, Volume, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, NULL);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureFsctl(Fixture, Volume, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, NULL);
    NtfsFixtureClose(Fixture, Volume);
    if (NT_SUCCESS(Status))
    {
        Fixture->VolumeDevice = NULL;
        Fixture->Vcb = NULL;
        Fixture->Vpb->Flags &= ~VPB_MOUNTED;
        Fixture->Vpb->DeviceObject = NULL;
    }
    return Status;
}

/* ------------------------------------------------------------------------
 * ntfslib's checker on the attached storage
 * ------------------------------------------------------------------------ */

static int
ChkRead(void *Context, uint64_t Offset, void *Buffer, uint32_t Length)
{
    UNREFERENCED_PARAMETER(Context);
    return NT_SUCCESS(DiskRead((LONGLONG)Offset, Length, Buffer)) ? 0 : -1;
}

int
NtfsFixtureCheck(PNTFS_FIXTURE Fixture, const char *Label)
{
    UNREFERENCED_PARAMETER(Fixture);
    return FixtureChkVolume(ChkRead, NULL, Label);
}

static int
ChkWrite(void *Context, uint64_t Offset, const void *Buffer, uint32_t Length)
{
    UNREFERENCED_PARAMETER(Context);
    return NT_SUCCESS(DiskWrite((LONGLONG)Offset, Length, Buffer)) ? 0 : -1;
}

int
NtfsFixtureRepair(PNTFS_FIXTURE Fixture, const char *Label, int *Unrecovered)
{
    UNREFERENCED_PARAMETER(Fixture);
    return FixtureChkRepair(ChkRead, ChkWrite, NULL, Label, Unrecovered);
}
