/*
 * ntfs_fixture - a formatted, mounted NTFS volume for host tests.
 *
 * The volume is formatted by ntfslib's real NtfsFormat() (fakedisk.c) and
 * mounted by the driver's own DriverEntry + IRP_MN_MOUNT_VOLUME.  Requests
 * then go through the driver's dispatch routines exactly as the I/O manager
 * sends them: each helper below builds one IRP, calls the NTFS driver
 * object's MajorFunction[] for it and returns the IRP's final status.
 *
 * The storage below the driver is the image file: this file defines the
 * blockdev.c entry points (NtfsReadDisk, NtfsWriteDisk, NtfsReadSectors,
 * NtfsDeviceIoControl, NtfsFlushDevice, NtfsReadDiskCached,
 * NtfsWriteDiskCached), which in the kernel send IRPs to the disk stack.
 * A test linking this fixture must not define them itself.
 */
#ifndef NTFS_FIXTURE_H
#define NTFS_FIXTURE_H

#include "ntfs.h"

/* Storage write observer: called after every write reaches the image (and
 * for flushes with Length 0, Flush TRUE).  Return a failure status to make
 * the write fail before it reaches the image (fault injection). */
typedef NTSTATUS (*NTFS_FIXTURE_IO_HOOK)(PVOID Context, LONGLONG Offset, ULONG Length,
                                         const UCHAR *Buffer, BOOLEAN Flush);

typedef struct _NTFS_FIXTURE
{
    int Fd;
    ULONGLONG PartitionOffset;      /* byte offset of the volume in the image */
    ULONGLONG Length;               /* volume length in bytes */
    ULONG SectorSize;
    BOOLEAN ReadOnlyMedia;          /* writes fail with STATUS_MEDIA_WRITE_PROTECTED */
    BOOLEAN Overlay;                /* writes go to an in-memory copy-on-write overlay */
    PDEVICE_OBJECT StorageDevice;   /* the disk device NTFS is mounted on */
    PVPB Vpb;
    PDEVICE_OBJECT VolumeDevice;    /* created by NtfsMountVolume */
    PDEVICE_EXTENSION Vcb;          /* VolumeDevice's extension */
    ULONGLONG Writes;
    ULONGLONG BytesWritten;
    ULONGLONG Flushes;
    NTFS_FIXTURE_IO_HOOK IoHook;
    PVOID IoHookContext;
    /* Requests carry SL_CASE_SENSITIVE (a FILE_FLAG_POSIX_SEMANTICS open). */
    BOOLEAN CaseSensitive;
    /* The volume stream's cache is write-back: up to WriteBackPages pages
     * stay dirty, the oldest are written (log first) as a lazy writer
     * would, and only a flush of the stream writes the others.  Set before
     * mounting; detaching without a dismount loses them, as a crash does. */
    BOOLEAN WriteBack;
    ULONG WriteBackPages;
    ULONGLONG LazyWrites;           /* pages the lazy writer wrote */
    ULONGLONG FlushWrites;          /* pages flushes of the stream wrote */
} NTFS_FIXTURE, *PNTFS_FIXTURE;

/* Creates Path as a Bytes-long image and formats it with ntfslib's
 * NtfsFormat (Label may be NULL, ClusterSize 0 = formatter default).
 * Returns 0 on success. */
int NtfsFixtureFormat(const char *Path, ULONGLONG Bytes, ULONG SectorSize,
                      ULONG ClusterSize, const WCHAR *Label);

/* Opens an image as the disk.  PartitionOffset/Length 0 = whole file.
 * Overlay: keep the image pristine (writes land in memory). */
NTSTATUS NtfsFixtureAttach(PNTFS_FIXTURE Fixture, const char *Path,
                           ULONGLONG PartitionOffset, ULONGLONG Length,
                           ULONG SectorSize, BOOLEAN ReadOnlyMedia, BOOLEAN Overlay);
VOID NtfsFixtureDetach(PNTFS_FIXTURE Fixture);

/* Runs DriverEntry once per process.  EnableWriteSupport is what the
 * registry value the driver reads at DriverEntry says (ReactOS setup sets
 * it); it must be the same for every call in one process. */
NTSTATUS NtfsFixtureLoadDriver(BOOLEAN EnableWriteSupport);

/* IRP_MJ_FILE_SYSTEM_CONTROL / IRP_MN_MOUNT_VOLUME on the attached disk. */
NTSTATUS NtfsFixtureMount(PNTFS_FIXTURE Fixture);

/* Opens the volume, locks it, dismounts it, closes the handle: the way an
 * offline tool takes a volume.  Everything the driver had dirty is written
 * by the dismount.  The fixture can be mounted again afterwards. */
NTSTATUS NtfsFixtureDismount(PNTFS_FIXTURE Fixture);

/* IRP_MJ_CREATE.  Path is volume-relative ("\\dir\\file", "\\" for the root,
 * "" for the volume itself), Related an open directory or NULL.  Disposition
 * is FILE_OPEN/FILE_CREATE/...; Options the FILE_* create options.
 * Information receives Irp->IoStatus.Information (FILE_OPENED/CREATED/...). */
NTSTATUS NtfsFixtureCreate(PNTFS_FIXTURE Fixture, PFILE_OBJECT Related, PCWSTR Path,
                           ACCESS_MASK DesiredAccess, ULONG FileAttributes,
                           ULONG ShareAccess, ULONG Disposition, ULONG Options,
                           PFILE_OBJECT *FileObject, PULONG_PTR Information);

/* IRP_MJ_CREATE with FILE_OPEN_BY_FILE_ID: the 8-byte file reference
 * (MFT index | sequence << 48) relative to an open handle of the volume. */
NTSTATUS NtfsFixtureOpenById(PNTFS_FIXTURE Fixture, PFILE_OBJECT Volume, ULONGLONG FileReference,
                             ACCESS_MASK DesiredAccess, PFILE_OBJECT *FileObject);

/* Shorthands: open existing / create new, full access, share all. */
NTSTATUS NtfsFixtureOpen(PNTFS_FIXTURE Fixture, PCWSTR Path, ULONG Options,
                         PFILE_OBJECT *FileObject);
NTSTATUS NtfsFixtureCreateFile(PNTFS_FIXTURE Fixture, PCWSTR Path, ULONG Options,
                               PFILE_OBJECT *FileObject);

/* IRP_MJ_CLEANUP then IRP_MJ_CLOSE, as the last handle and reference go. */
NTSTATUS NtfsFixtureClose(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject);
/* IRP_MJ_FLUSH_BUFFERS (FlushFileBuffers) of the file. */
NTSTATUS NtfsFixtureFlush(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject);

NTSTATUS NtfsFixtureQueryInformation(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                                     FILE_INFORMATION_CLASS Class, PVOID Buffer,
                                     ULONG Length, PULONG_PTR Returned);
NTSTATUS NtfsFixtureSetInformation(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                                   FILE_INFORMATION_CLASS Class, PVOID Buffer,
                                   ULONG Length, PFILE_OBJECT TargetFileObject,
                                   BOOLEAN ReplaceIfExists);

/* IRP_MJ_FILE_SYSTEM_CONTROL / IRP_MN_USER_FS_REQUEST with the buffer
 * convention of the code's transfer method. */
NTSTATUS NtfsFixtureFsctl(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, ULONG Code,
                          PVOID In, ULONG InLength, PVOID Out, ULONG OutLength,
                          PULONG_PTR Returned);

/* IRP_MJ_READ / IRP_MJ_WRITE.  NonCached sets IRP_NOCACHE (the request must
 * then be sector aligned, as for a FILE_NO_INTERMEDIATE_BUFFERING handle). */
NTSTATUS NtfsFixtureRead(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, LONGLONG Offset,
                         PVOID Buffer, ULONG Length, BOOLEAN NonCached, PULONG_PTR Done);
NTSTATUS NtfsFixtureWrite(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, LONGLONG Offset,
                          const VOID *Buffer, ULONG Length, BOOLEAN NonCached, PULONG_PTR Done);

NTSTATUS NtfsFixtureQueryDirectory(PNTFS_FIXTURE Fixture, PFILE_OBJECT Directory,
                                   FILE_INFORMATION_CLASS Class, PCWSTR Pattern,
                                   BOOLEAN Restart, BOOLEAN Single, PVOID Buffer,
                                   ULONG Length, PULONG_PTR Returned);

NTSTATUS NtfsFixtureQueryVolume(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                                FS_INFORMATION_CLASS Class, PVOID Buffer, ULONG Length,
                                PULONG_PTR Returned);

NTSTATUS NtfsFixtureQueryEa(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer,
                            ULONG Length, PVOID EaList, ULONG EaListLength,
                            BOOLEAN Restart, PULONG_PTR Returned);
NTSTATUS NtfsFixtureSetEa(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer,
                          ULONG Length);

NTSTATUS NtfsFixtureQuerySecurity(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                                  SECURITY_INFORMATION Information, PVOID Buffer,
                                  ULONG Length, PULONG_PTR Returned);
NTSTATUS NtfsFixtureSetSecurity(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject,
                                SECURITY_INFORMATION Information,
                                PSECURITY_DESCRIPTOR Descriptor);

NTSTATUS NtfsFixtureQueryQuota(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer,
                               ULONG Length, PVOID SidList, ULONG SidListLength,
                               PSID StartSid, BOOLEAN Restart, BOOLEAN Single,
                               PULONG_PTR Returned);
NTSTATUS NtfsFixtureSetQuota(PNTFS_FIXTURE Fixture, PFILE_OBJECT FileObject, PVOID Buffer,
                             ULONG Length);

/* Reads raw volume bytes / one file record (fixed up) straight from the
 * storage, bypassing the driver: the on-disk truth a test checks against. */
NTSTATUS NtfsFixtureReadRaw(PNTFS_FIXTURE Fixture, LONGLONG Offset, PVOID Buffer, ULONG Length);
NTSTATUS NtfsFixtureWriteRaw(PNTFS_FIXTURE Fixture, LONGLONG Offset, const VOID *Buffer,
                             ULONG Length);

/* Grows the partition under the volume to NewLength bytes (the image is
 * extended with zeros), as a partition tool would before
 * FSCTL_EXTEND_VOLUME. */
NTSTATUS NtfsFixtureGrowPartition(PNTFS_FIXTURE Fixture, ULONGLONG NewLength);

/* A handle for an open file object, as a caller passes in
 * MOVE_FILE_DATA.FileHandle (resolved by ObReferenceObjectByHandle). */
HANDLE NtfsFixtureHandle(PFILE_OBJECT FileObject);

/* The NTFS_FCB / file reference behind an open file object. */
#define NtfsFixtureFcb(FileObject) ((PNTFS_FCB)(FileObject)->FsContext)

/* Runs ntfslib's checker (NtfsChkVolume, read-only) on the attached
 * storage.  Returns the checker's ExitStatus (0 = clean) and prints its
 * issues; -1 when the checker could not run. */
int NtfsFixtureCheck(PNTFS_FIXTURE Fixture, const char *Label);
/* chkdsk /f of the attached, unmounted volume (FixtureChkRepair). */
int NtfsFixtureRepair(PNTFS_FIXTURE Fixture, const char *Label, int *Unrecovered);

#endif /* NTFS_FIXTURE_H */
