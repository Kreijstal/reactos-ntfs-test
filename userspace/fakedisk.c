/*
 * fakedisk - the block device under ntfslib's real NtfsFormat().
 *
 * Compiled with -I ntfslib_host_inc (the host NDK stand-in that ntfslib.c,
 * files.c and bootsect.c are compiled against), where the Nt and Rtl names
 * below are macro-renamed to FakeDisk*.  Nothing of the format itself is
 * implemented here: layout, metafiles and boot sector all come from the tree.
 *
 * Device model: a partition mounted by RAW, as setup formats it.
 *   - NtOpenFile succeeds only for the inserted device's name.
 *   - IOCTL_DISK_GET_LENGTH_INFO / GET_DRIVE_GEOMETRY / GET_PARTITION_INFO_EX
 *     describe it from the FAKEDISK.
 *   - FSCTL_LOCK_VOLUME / DISMOUNT / UNLOCK are tracked; DISMOUNT without a
 *     lock is a caller error and fails.
 *   - Writes must be sector-aligned and inside the partition, as a disk
 *     requires.  FILE_WRITE_THROUGH (SL_WRITE_THROUGH -> FUA) is modelled by
 *     flushing the backing store after every write.
 *   - NtFlushBuffersFile fails: RAW has no IRP_MJ_FLUSH_BUFFERS handler, so
 *     the I/O manager fails a flush on its volume handle.  Ordering has to
 *     come from write-through.
 */
#include "ntfslib_host.h"

#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "fakedisk.h"

volatile FAKEDISK_SHARED_DATA FakeDiskSharedUserData;

static FAKEDISK *g_disk;
static int g_write_through;

#define FAKE_DISK_HANDLE ((HANDLE)(ULONG_PTR)0x4B534446)   /* 'FDSK' */

static void
check_handle(HANDLE h)
{
    if (h != FAKE_DISK_HANDLE || !g_disk || !g_disk->Open) {
        fprintf(stderr, "fakedisk: call on unknown handle %p\n", h);
        abort();
    }
}

static int
name_matches(const UNICODE_STRING *Name)
{
    size_t n = 0;

    if (!Name || !g_disk || !g_disk->Name)
        return 0;
    while (g_disk->Name[n])
        n++;
    return Name->Length == n * sizeof(WCHAR) &&
           memcmp(Name->Buffer, g_disk->Name, Name->Length) == 0;
}

NTSTATUS
NtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
           POBJECT_ATTRIBUTES ObjectAttributes, PIO_STATUS_BLOCK Iosb,
           ULONG ShareAccess, ULONG OpenOptions)
{
    (void)DesiredAccess; (void)ShareAccess;
    Iosb->Information = 0;
    if (!ObjectAttributes || !name_matches(ObjectAttributes->ObjectName))
        return Iosb->Status = STATUS_OBJECT_NAME_NOT_FOUND;
    if (g_disk->Open)
        return Iosb->Status = STATUS_UNSUCCESSFUL;   /* opened once by the formatter */
    g_disk->Open = 1;
    g_write_through = (OpenOptions & FILE_WRITE_THROUGH) != 0;
    *FileHandle = FAKE_DISK_HANDLE;
    return Iosb->Status = STATUS_SUCCESS;
}

NTSTATUS
NtDeviceIoControlFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine,
                      PVOID ApcContext, PIO_STATUS_BLOCK Iosb, ULONG IoControlCode,
                      PVOID InputBuffer, ULONG InputLength,
                      PVOID OutputBuffer, ULONG OutputLength)
{
    ULONG bps;

    (void)Event; (void)ApcRoutine; (void)ApcContext; (void)InputBuffer; (void)InputLength;
    check_handle(FileHandle);
    bps = g_disk->SectorSize;
    Iosb->Information = 0;

    switch (IoControlCode) {
    case IOCTL_DISK_GET_LENGTH_INFO: {
        GET_LENGTH_INFORMATION *li = OutputBuffer;
        if (OutputLength < sizeof(*li))
            return Iosb->Status = STATUS_BUFFER_TOO_SMALL;
        li->Length.QuadPart = (LONGLONG)g_disk->Length;
        Iosb->Information = sizeof(*li);
        break;
    }
    case IOCTL_DISK_GET_DRIVE_GEOMETRY: {
        DISK_GEOMETRY *g = OutputBuffer;
        if (OutputLength < sizeof(*g))
            return Iosb->Status = STATUS_BUFFER_TOO_SMALL;
        memset(g, 0, sizeof(*g));
        g->MediaType = FixedMedia;
        g->TracksPerCylinder = 255;
        g->SectorsPerTrack = 63;
        g->BytesPerSector = bps;
        g->Cylinders.QuadPart =
            (LONGLONG)((g_disk->PartitionOffset + g_disk->Length) / bps / (255 * 63));
        Iosb->Information = sizeof(*g);
        break;
    }
    case IOCTL_DISK_GET_PARTITION_INFO_EX: {
        PARTITION_INFORMATION_EX *pi = OutputBuffer;
        if (OutputLength < sizeof(*pi))
            return Iosb->Status = STATUS_BUFFER_TOO_SMALL;
        memset(pi, 0, sizeof(*pi));
        pi->PartitionStyle = PARTITION_STYLE_MBR;
        pi->StartingOffset.QuadPart = (LONGLONG)g_disk->PartitionOffset;
        pi->PartitionLength.QuadPart = (LONGLONG)g_disk->Length;
        pi->PartitionNumber = 1;
        Iosb->Information = sizeof(*pi);
        break;
    }
    default:
        fprintf(stderr, "fakedisk: unexpected IOCTL 0x%08x\n", IoControlCode);
        return Iosb->Status = STATUS_INVALID_DEVICE_REQUEST;
    }
    return Iosb->Status = STATUS_SUCCESS;
}

NTSTATUS
NtFsControlFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine,
                PVOID ApcContext, PIO_STATUS_BLOCK Iosb, ULONG FsControlCode,
                PVOID InputBuffer, ULONG InputLength,
                PVOID OutputBuffer, ULONG OutputLength)
{
    (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputLength; (void)OutputBuffer; (void)OutputLength;
    check_handle(FileHandle);
    Iosb->Information = 0;
    switch (FsControlCode) {
    case FSCTL_LOCK_VOLUME:
        if (g_disk->Locked)
            return Iosb->Status = STATUS_ACCESS_DENIED;
        g_disk->Locked = 1;
        break;
    case FSCTL_DISMOUNT_VOLUME:
        if (!g_disk->Locked)
            return Iosb->Status = STATUS_ACCESS_DENIED;
        g_disk->Dismounted = 1;
        break;
    case FSCTL_UNLOCK_VOLUME:
        if (!g_disk->Locked)
            return Iosb->Status = STATUS_NOT_LOCKED;
        g_disk->Locked = 0;
        break;
    default:
        fprintf(stderr, "fakedisk: unexpected FSCTL 0x%08x\n", FsControlCode);
        return Iosb->Status = STATUS_INVALID_DEVICE_REQUEST;
    }
    return Iosb->Status = STATUS_SUCCESS;
}

NTSTATUS
NtWriteFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine,
            PVOID ApcContext, PIO_STATUS_BLOCK Iosb, PVOID Buffer, ULONG Length,
            PLARGE_INTEGER ByteOffset, PULONG Key)
{
    ULONG bps;

    (void)Event; (void)ApcRoutine; (void)ApcContext; (void)Key;
    check_handle(FileHandle);
    bps = g_disk->SectorSize;
    Iosb->Information = 0;
    if (!ByteOffset || ByteOffset->QuadPart < 0 ||
        (ULONGLONG)ByteOffset->QuadPart + Length > g_disk->Length ||
        (ByteOffset->QuadPart % bps) != 0 || (Length % bps) != 0) {
        fprintf(stderr, "fakedisk: bad write off=%lld len=%u (partition %llu bytes)\n",
                ByteOffset ? (long long)ByteOffset->QuadPart : -1LL, Length,
                (unsigned long long)g_disk->Length);
        g_disk->IoError = 1;
        return Iosb->Status = STATUS_INVALID_PARAMETER;
    }
    if (g_disk->Write(g_disk->Context, (ULONGLONG)ByteOffset->QuadPart, Buffer, Length) != 0 ||
        (g_write_through && g_disk->Flush && g_disk->Flush(g_disk->Context) != 0)) {
        g_disk->IoError = 1;
        return Iosb->Status = STATUS_DEVICE_DATA_ERROR;
    }
    g_disk->Writes++;
    g_disk->BytesWritten += Length;
    Iosb->Information = Length;
    return Iosb->Status = STATUS_SUCCESS;
}

NTSTATUS
NtFlushBuffersFile(HANDLE FileHandle, PIO_STATUS_BLOCK Iosb)
{
    check_handle(FileHandle);
    g_disk->FlushesRefused++;
    Iosb->Information = 0;
    return Iosb->Status = STATUS_INVALID_DEVICE_REQUEST;
}

NTSTATUS
NtClose(HANDLE Handle)
{
    check_handle(Handle);
    g_disk->Open = 0;
    return STATUS_SUCCESS;
}

ULONG NTAPI
NtGetTickCount(VOID)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (ULONG)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

PVOID
RtlAllocateHeap(HANDLE Heap, ULONG Flags, SIZE_T Size)
{
    (void)Heap;
    return (Flags & HEAP_ZERO_MEMORY) ? calloc(1, Size ? Size : 1) : malloc(Size ? Size : 1);
}

BOOLEAN
RtlFreeHeap(HANDLE Heap, ULONG Flags, PVOID Ptr)
{
    (void)Heap; (void)Flags;
    free(Ptr);
    return TRUE;
}

HANDLE
RtlGetProcessHeap(VOID)
{
    return (HANDLE)(ULONG_PTR)1;
}

/* Host stand-in, NOT sdk/lib/rtl/random.c: ComputeLayout() only uses it to
 * draw the volume serial number, so any LCG over the seed will do. */
ULONG
RtlRandom(PULONG Seed)
{
    ULONG Rand = (ULONG)(((ULONGLONG)*Seed * 0x7fffffedULL + 0x7fffffc3ULL) % 0x7fffffffULL);
    *Seed = (ULONG)(((ULONGLONG)Rand * 0x7fffffedULL + 0x7fffffc3ULL) % 0x7fffffffULL);
    return Rand;
}

static void
set_shared_time(void)
{
    struct timespec ts;
    ULONGLONG t;

    clock_gettime(CLOCK_REALTIME, &ts);
    /* 100 ns units since 1601-01-01 */
    t = (ULONGLONG)ts.tv_sec * 10000000ULL + (ULONGLONG)ts.tv_nsec / 100 +
        116444736000000000ULL;
    FakeDiskSharedUserData.SystemTime.High2Time = (LONG)(t >> 32);
    FakeDiskSharedUserData.SystemTime.LowPart = (ULONG)t;
    FakeDiskSharedUserData.SystemTime.High1Time = (LONG)(t >> 32);
}

int
FakeDiskInsert(FAKEDISK *Disk)
{
    if (g_disk || !Disk || !Disk->Name || !Disk->Write || !Disk->SectorSize ||
        Disk->Length == 0 || (Disk->Length % Disk->SectorSize) != 0)
        return -1;
    Disk->Writes = Disk->BytesWritten = 0;
    Disk->IoError = Disk->Open = Disk->Locked = Disk->Dismounted = 0;
    Disk->FlushesRefused = 0;
    g_disk = Disk;
    set_shared_time();
    return 0;
}

void
FakeDiskRemove(FAKEDISK *Disk)
{
    if (g_disk == Disk)
        g_disk = NULL;
}

void
FakeDiskInitString(FAKEDISK_STRING *String, const uint16_t *Source)
{
    size_t n = 0;

    while (Source[n])
        n++;
    String->Buffer = (uint16_t *)Source;
    String->Length = (uint16_t)(n * sizeof(uint16_t));
    String->MaximumLength = (uint16_t)((n + 1) * sizeof(uint16_t));
}

int
FakeDiskFileWrite(void *Context, uint64_t Offset, const void *Buffer, uint32_t Length)
{
    FAKEDISK_FILE *f = Context;
    return pwrite(f->Fd, Buffer, Length, (off_t)(f->PartitionOffset + Offset)) ==
           (ssize_t)Length ? 0 : -1;
}

int
FakeDiskFileFlush(void *Context)
{
    FAKEDISK_FILE *f = Context;
    return fdatasync(f->Fd);
}

int
FakeDiskFormatFile(int Fd, uint64_t PartitionOffset, uint64_t Length,
                   uint32_t SectorSize, uint32_t ClusterSize, const uint16_t *Label)
{
    static const uint16_t Name[] = { '\\','D','e','v','i','c','e','\\','H','o','s','t',
                                     'I','m','a','g','e', 0 };
    FAKEDISK_FILE File = { Fd, PartitionOffset };
    FAKEDISK Disk;
    FAKEDISK_STRING Root, LabelString;
    unsigned char Ok;

    memset(&Disk, 0, sizeof(Disk));
    Disk.Name = Name;
    Disk.Length = Length;
    Disk.SectorSize = SectorSize;
    Disk.PartitionOffset = PartitionOffset;
    Disk.Context = &File;
    Disk.Write = FakeDiskFileWrite;
    Disk.Flush = FakeDiskFileFlush;
    if (FakeDiskInsert(&Disk) != 0)
        return -1;

    FakeDiskInitString(&Root, Name);
    if (Label)
        FakeDiskInitString(&LabelString, Label);
    Ok = NtfsFormat(&Root, NULL, TRUE, FALSE, FAKEDISK_FIXED_MEDIA,
                    Label ? &LabelString : NULL, ClusterSize);
    FakeDiskRemove(&Disk);

    fprintf(stderr, "fakedisk: NtfsFormat() %s: %llu writes, %llu bytes, %llu x %u-byte "
            "sectors at offset %llu, cluster %u\n", Ok ? "succeeded" : "FAILED",
            (unsigned long long)Disk.Writes, (unsigned long long)Disk.BytesWritten,
            (unsigned long long)(Length / SectorSize), SectorSize,
            (unsigned long long)PartitionOffset, ClusterSize);
    if (Disk.Open || Disk.Locked) {
        fprintf(stderr, "fakedisk: NtfsFormat left the volume %s\n",
                Disk.Open ? "open" : "locked");
        return -1;
    }
    return (Ok && !Disk.IoError) ? 0 : -1;
}
