/*
 * Disk layer for drivers that use the blockdev.c IO-run engine
 * (upstream ReactOS's NTFS: NtfsInitIoRunList / NtfsAddIoRun /
 * NtfsPerformIrpIoRuns / NtfsFreeIoRunList).
 *
 * The real engine builds IRPs and MDLs and sends them down the storage
 * stack; none of that exists in userspace.  What the core files need from it
 * is "transfer these {Lbo, ByteCount} pieces into/out of this buffer", so
 * every run is handed to the test's own NtfsReadDisk / NtfsWriteDisk (each
 * test already implements those over its image fd).  The run-list
 * bookkeeping follows blockdev.c exactly, including the merge of a piece
 * that continues the previous one.  Sparse runs read as zeroes and are
 * rejected on write, which is the contract blockdev.c documents.
 *
 * This file is linked from a static archive, so it is only pulled in for
 * drivers whose core references the IO-run API; on a driver without it the
 * IO-run part compiles to nothing (NTFS_HAS_IO_RUNS is probed per tree).
 *
 * blockdev.c's two other device requests, NtfsDeviceIoControl and
 * NtfsFlushDevice, send IRPs down the storage stack too.  A test whose
 * image device answers them (ntfs_fixture.c) defines them; for the others
 * these weak definitions abort like the unimplemented routines in
 * ntfs_kernel.c.
 */
#include "ntfs_features.h"

#ifdef NTFS_HAS_IO_RUNS

/* Every test defines NtfsReadDisk; read-only tests may not define a writer. */
extern NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                              ULONG Length, ULONG SectorSize, const PUCHAR Buffer)
    __attribute__((weak));

VOID
NtfsInitIoRunList(OUT PNTFS_IO_RUN_LIST RunList)
{
    RunList->Runs = RunList->StackRuns;
    RunList->Capacity = NTFS_MAX_IO_RUNS_ON_STACK;
    RunList->Count = 0;
    RunList->TotalLength = 0;
}

NTSTATUS
NtfsAddIoRun(IN OUT PNTFS_IO_RUN_LIST RunList, IN LONGLONG Lbo, IN ULONG ByteCount)
{
    PNTFS_IO_RUN LastRun;
    PNTFS_IO_RUN NewRuns;
    ULONG NewCapacity;

    if (ByteCount == 0)
        return STATUS_SUCCESS;

    if (RunList->Count != 0)
    {
        LastRun = &RunList->Runs[RunList->Count - 1];
        if (LastRun->ByteCount <= MAXULONG - ByteCount &&
            ((Lbo == NTFS_SPARSE_LBO && LastRun->Lbo == NTFS_SPARSE_LBO) ||
             (Lbo != NTFS_SPARSE_LBO && LastRun->Lbo != NTFS_SPARSE_LBO &&
              LastRun->Lbo + LastRun->ByteCount == Lbo)))
        {
            LastRun->ByteCount += ByteCount;
            RunList->TotalLength += ByteCount;
            return STATUS_SUCCESS;
        }
    }

    if (RunList->Count == RunList->Capacity)
    {
        NewCapacity = RunList->Capacity * 2;
        NewRuns = malloc(NewCapacity * sizeof(NTFS_IO_RUN));
        if (NewRuns == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        memcpy(NewRuns, RunList->Runs, RunList->Count * sizeof(NTFS_IO_RUN));
        if (RunList->Runs != RunList->StackRuns)
            free(RunList->Runs);
        RunList->Runs = NewRuns;
        RunList->Capacity = NewCapacity;
    }

    LastRun = &RunList->Runs[RunList->Count];
    LastRun->Lbo = Lbo;
    LastRun->BufferOffset = RunList->TotalLength;
    LastRun->ByteCount = ByteCount;
    LastRun->SavedIrp = NULL;
    RunList->Count++;
    RunList->TotalLength += ByteCount;
    return STATUS_SUCCESS;
}

VOID
NtfsFreeIoRunList(IN OUT PNTFS_IO_RUN_LIST RunList)
{
    if (RunList->Runs != RunList->StackRuns && RunList->Runs != NULL)
        free(RunList->Runs);
    RunList->Runs = NULL;
    RunList->Count = 0;
    RunList->Capacity = 0;
    RunList->TotalLength = 0;
}

static NTSTATUS
ShimPerformRuns(PDEVICE_OBJECT DeviceObject, UCHAR MajorFunction, ULONG SectorSize,
                PUCHAR Buffer, PNTFS_IO_RUN_LIST RunList, BOOLEAN Override,
                PULONG BytesTransferred)
{
    ULONG i, Done = 0;
    NTSTATUS Status = STATUS_SUCCESS;

    if (BytesTransferred)
        *BytesTransferred = 0;

    for (i = 0; i < RunList->Count; i++)
    {
        PNTFS_IO_RUN Run = &RunList->Runs[i];
        PUCHAR Piece = Buffer + Run->BufferOffset;

        if (MajorFunction == IRP_MJ_READ)
        {
            if (Run->Lbo == NTFS_SPARSE_LBO)
                memset(Piece, 0, Run->ByteCount);
            else
                Status = NtfsReadDisk(DeviceObject, Run->Lbo, Run->ByteCount,
                                      SectorSize, Piece, Override);
        }
        else if (MajorFunction == IRP_MJ_WRITE)
        {
            if (Run->Lbo == NTFS_SPARSE_LBO)
                Status = STATUS_NOT_IMPLEMENTED;
            else if (NtfsWriteDisk == NULL)
                Status = STATUS_MEDIA_WRITE_PROTECTED;
            else
                Status = NtfsWriteDisk(DeviceObject, Run->Lbo, Run->ByteCount,
                                       SectorSize, Piece);
        }
        else
        {
            Status = STATUS_INVALID_DEVICE_REQUEST;
        }

        if (!NT_SUCCESS(Status))
            break;
        Done += Run->ByteCount;
    }

    if (BytesTransferred)
        *BytesTransferred = Done;
    return Status;
}

NTSTATUS
NtfsPerformIoRuns(IN PDEVICE_OBJECT DeviceObject, IN UCHAR MajorFunction,
                  IN ULONG SectorSize, IN OUT PUCHAR Buffer,
                  IN PNTFS_IO_RUN_LIST RunList, IN BOOLEAN Override,
                  OUT PULONG BytesTransferred OPTIONAL)
{
    return ShimPerformRuns(DeviceObject, MajorFunction, SectorSize, Buffer,
                           RunList, Override, BytesTransferred);
}

/* The IRP only selects zero-copy forwarding in blockdev.c; the data path is
 * the same buffer either way. */
NTSTATUS
NtfsPerformIrpIoRuns(IN PDEVICE_OBJECT DeviceObject, IN UCHAR MajorFunction,
                     IN ULONG SectorSize, IN PIRP Irp, IN OUT PUCHAR Buffer,
                     IN PNTFS_IO_RUN_LIST RunList, IN BOOLEAN Override,
                     OUT PULONG BytesTransferred)
{
    (void)Irp;
    return ShimPerformRuns(DeviceObject, MajorFunction, SectorSize, Buffer,
                           RunList, Override, BytesTransferred);
}

#endif /* NTFS_HAS_IO_RUNS */

#define IO_SHIM_UNIMPLEMENTED() \
    do { fprintf(stderr, "upstream_io_shim: unimplemented %s called\n", __func__); abort(); } while (0)

__attribute__((weak))
NTSTATUS
NtfsDeviceIoControl(IN PDEVICE_OBJECT DeviceObject, IN ULONG ControlCode,
                    IN PVOID InputBuffer, IN ULONG InputBufferSize,
                    IN OUT PVOID OutputBuffer, IN OUT PULONG OutputBufferSize,
                    IN BOOLEAN Override)
{
    IO_SHIM_UNIMPLEMENTED();
}

__attribute__((weak))
NTSTATUS
NtfsFlushDevice(IN PDEVICE_OBJECT DeviceObject)
{
    IO_SHIM_UNIMPLEMENTED();
}
