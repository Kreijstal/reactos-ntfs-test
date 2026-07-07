/*
 * Mount-gate tests for the $LogFile restart-page VERSION check
 * (LFS 2.0 interop, Kreijstal/reactos#34 follow-up):
 *
 *   - NtfsLfsEvaluateRestartPair — the worker NtfsLfsCheckCleanShutdown
 *     runs once the two restart pages are in memory.  NtfsMountVolume
 *     ORs VCB_VOLUME_READ_ONLY into Vcb->Flags when it returns
 *     non-SUCCESS (dirty log, unchanged behavior) *or* when it sets
 *     Vcb->LogFileVersionUnsupported (clean log, but LFS 2.0+ format
 *     introduced by Windows 8 — a 1.x-era implementation must not
 *     write such a volume).
 *
 * Pages are produced by the driver's own writer, NtfsLfsBuildRestartPage
 * (lfs.c), so the version fields sit exactly where the parser reads them
 * (header offsets NTFS_LFS_RSTR_MAJOR/MINOR_VERSION_OFFSET = 0x18/0x1A);
 * the 2.0 cases then stamp the major-version USHORT, which is safe
 * post-fixup because 0x18 is not a sector-tail sentinel position.
 *
 * Matrix:
 *
 *   1. Clean 1.0 pair            -> SUCCESS, not dirty, version supported.
 *   2. Clean 1.9 pair            -> SUCCESS, not dirty, version supported
 *                                   (any 1.x minor stays writable).
 *   3. Clean 2.0 pair            -> SUCCESS (log IS clean) but
 *                                   LogFileVersionUnsupported set — the
 *                                   mount gate turns this into RO.
 *   4. Dirty 2.0 pair            -> LOG_FILE_FULL exactly like a dirty
 *                                   1.x pair (dirty handling unchanged),
 *                                   version capture still reported.
 *   5. Corrupt primary magic     -> LOG_FILE_FULL, version NOT captured
 *                                   (never read from an unparsed page).
 *   6. Both pages blank          -> SUCCESS (freshly-formatted volume,
 *                                   existing behavior), version zero.
 *   7. Torn backup restart area  -> LOG_FILE_FULL (existing behavior),
 *                                   version capture from valid primary.
 *
 * No disk I/O.  Same stub set as test_lfsparse.c.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs.h"

/* Harness-side stubs the driver .c files expect ---------------------------- */

static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                      ULONG Length, ULONG SectorSize, PUCHAR Buffer, BOOLEAN Override)
{
    (void)DeviceObject; (void)StartingOffset; (void)Length;
    (void)SectorSize; (void)Buffer; (void)Override;
    return STATUS_UNSUCCESSFUL;
}

NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                       ULONG Length, ULONG SectorSize, const PUCHAR Buffer)
{
    (void)DeviceObject; (void)StartingOffset; (void)Length;
    (void)SectorSize; (void)Buffer;
    return STATUS_MEDIA_WRITE_PROTECTED;
}

NTSTATUS NtfsReadDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, PUCHAR Buf)
{ (void)Vcb; (void)Off; (void)Len; (void)Buf; return STATUS_UNSUCCESSFUL; }

NTSTATUS NtfsWriteDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, const PUCHAR Buf)
{ (void)Vcb; (void)Off; (void)Len; (void)Buf; return STATUS_MEDIA_WRITE_PROTECTED; }

NTSTATUS NtfsReadSectors(PDEVICE_OBJECT DevObj, ULONG Sec, ULONG Cnt, ULONG SzSec, PUCHAR Buf, BOOLEAN Ov)
{ (void)DevObj; (void)Sec; (void)Cnt; (void)SzSec; (void)Buf; (void)Ov;
  return STATUS_UNSUCCESSFUL; }

PFILE_RECORD_HEADER NtfsCreateEmptyFileRecord(PDEVICE_EXTENSION Vcb)
{ (void)Vcb; return NULL; }

NTSTATUS NtfsAllocateClusters(PDEVICE_EXTENSION DeviceExt, ULONG FirstDesiredCluster,
                              ULONG DesiredClusters, PULONG FirstAssignedCluster,
                              PULONG AssignedClusters)
{
    (void)DeviceExt; (void)FirstDesiredCluster; (void)DesiredClusters;
    if (FirstAssignedCluster) *FirstAssignedCluster = 0;
    if (AssignedClusters) *AssignedClusters = 0;
    return STATUS_UNSUCCESSFUL;
}

ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION DeviceExt, PFILE_RECORD_HEADER FileRecord,
                          PCWSTR Stream, ULONG StreamLength, PULONGLONG AllocatedSize)
{ (void)DeviceExt; (void)FileRecord; (void)Stream; (void)StreamLength;
  if (AllocatedSize) *AllocatedSize = 0; return 0; }

ULONGLONG NtfsGetFreeClusters(PDEVICE_EXTENSION DeviceExt) { (void)DeviceExt; return 10000; }

/* -------------------------------------------------------------------------- */

#define PAGE_BYTES    4096
#define SECTOR_BYTES   512
#define LOGFILE_BYTES (4 * 1024 * 1024)

static int g_failures = 0;

#define EXPECT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        g_failures++; \
    } \
} while (0)

static void InitVcb(PDEVICE_EXTENSION Vcb)
{
    memset(Vcb, 0, sizeof(*Vcb));
    Vcb->Identifier.Type = NTFS_TYPE_VCB;
    Vcb->Identifier.Size = sizeof(NTFS_TYPE_VCB);
    Vcb->NtfsInfo.BytesPerSector = SECTOR_BYTES;
    Vcb->NtfsInfo.SectorsPerCluster = 8;
    Vcb->NtfsInfo.BytesPerCluster = Vcb->NtfsInfo.BytesPerSector * Vcb->NtfsInfo.SectorsPerCluster;
}

/* Build a primary+backup pair with the driver's own restart-page writer so
 * the layout is exactly what a driver- or mkntfs-formatted volume carries.
 * The two calls are deterministic, so the copies come out byte-identical
 * (the agreement check in the evaluator sees them as one). */
static void BuildPair(PDEVICE_EXTENSION Vcb, PUCHAR Pages, BOOLEAN Clean,
                      ULONG LastLsnDataLength)
{
    NTSTATUS Status;

    Status = NtfsLfsBuildRestartPage(Vcb, Pages, PAGE_BYTES,
                                     LOGFILE_BYTES, 0, LastLsnDataLength, Clean);
    EXPECT(Status == STATUS_SUCCESS, "primary restart page builds");
    Status = NtfsLfsBuildRestartPage(Vcb, Pages + PAGE_BYTES, PAGE_BYTES,
                                     LOGFILE_BYTES, 0, LastLsnDataLength, Clean);
    EXPECT(Status == STATUS_SUCCESS, "backup restart page builds");
}

/* Stamp a version into an already-built page.  0x18/0x1A are plain header
 * bytes (not sector-tail sentinel positions), so the USA stays valid. */
static void StampVersion(PUCHAR Page, USHORT Major, USHORT Minor)
{
    *(USHORT *)(Page + NTFS_LFS_RSTR_MAJOR_VERSION_OFFSET) = Major;
    *(USHORT *)(Page + NTFS_LFS_RSTR_MINOR_VERSION_OFFSET) = Minor;
}

/* --- Tests -------------------------------------------------------------- */

static void TestClean10Writable(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    BuildPair(&Vcb, Pages, TRUE, 0);

    Status = NtfsLfsEvaluateRestartPair(&Vcb, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_SUCCESS, "clean 1.0 pair evaluates SUCCESS");
    EXPECT(Vcb.LogFileDirty == FALSE, "clean 1.0 pair not dirty");
    EXPECT(Vcb.LogFileMajorVersion == 1, "1.0 major version captured");
    EXPECT(Vcb.LogFileMinorVersion == 0, "1.0 minor version captured");
    EXPECT(Vcb.LogFileVersionUnsupported == FALSE,
           "1.0 volume stays writable (no version gate)");
}

static void TestClean1xWritable(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    BuildPair(&Vcb, Pages, TRUE, 0);
    StampVersion(Pages, 1, 9);
    StampVersion(Pages + PAGE_BYTES, 1, 9);

    Status = NtfsLfsEvaluateRestartPair(&Vcb, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_SUCCESS, "clean 1.9 pair evaluates SUCCESS");
    EXPECT(Vcb.LogFileDirty == FALSE, "clean 1.9 pair not dirty");
    EXPECT(Vcb.LogFileMajorVersion == 1 && Vcb.LogFileMinorVersion == 9,
           "1.9 version captured");
    EXPECT(Vcb.LogFileVersionUnsupported == FALSE,
           "any 1.x minor version stays writable");
}

static void TestClean20ReadOnly(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    BuildPair(&Vcb, Pages, TRUE, 0);
    StampVersion(Pages, 2, 0);
    StampVersion(Pages + PAGE_BYTES, 2, 0);

    Status = NtfsLfsEvaluateRestartPair(&Vcb, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_SUCCESS,
           "clean 2.0 pair still evaluates SUCCESS (log IS clean)");
    EXPECT(Vcb.LogFileDirty == FALSE, "clean 2.0 pair not dirty");
    EXPECT(Vcb.LogFileMajorVersion == 2 && Vcb.LogFileMinorVersion == 0,
           "2.0 version captured");
    EXPECT(Vcb.LogFileVersionUnsupported == TRUE,
           "LFS 2.0 flagged unsupported -> mount gates volume read-only");
}

static void TestDirty20StaysDirty(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    /* Non-clean landmark: CLEAN flag absent + open-transaction length. */
    BuildPair(&Vcb, Pages, FALSE, 64);
    StampVersion(Pages, 2, 0);
    StampVersion(Pages + PAGE_BYTES, 2, 0);

    Status = NtfsLfsEvaluateRestartPair(&Vcb, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_LOG_FILE_FULL,
           "dirty 2.0 pair keeps today's dirty verdict");
    EXPECT(Vcb.LogFileDirty == TRUE, "dirty 2.0 pair marked dirty");
    EXPECT(Vcb.LogFileVersionUnsupported == TRUE,
           "version capture still reported on a dirty valid page");
}

static void TestCorruptPrimaryUnchanged(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    BuildPair(&Vcb, Pages, TRUE, 0);

    /* Wreck the primary's magic; backup keeps RSTR, so this is the
     * partial-magic (torn) case -> dirty, NOT the both-blank case. */
    *(ULONG *)Pages = NRH_FILE_TYPE;

    Status = NtfsLfsEvaluateRestartPair(&Vcb, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_LOG_FILE_FULL,
           "corrupt primary keeps today's dirty verdict");
    EXPECT(Vcb.LogFileDirty == TRUE, "corrupt primary marked dirty");
    EXPECT(Vcb.LogFileMajorVersion == 0 && Vcb.LogFileMinorVersion == 0,
           "version never read from an unparsed page");
    EXPECT(Vcb.LogFileVersionUnsupported == FALSE,
           "no version gate without a valid restart page");
}

static void TestBlankPairUnchanged(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    memset(Pages, 0, sizeof(Pages));

    Status = NtfsLfsEvaluateRestartPair(&Vcb, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_SUCCESS,
           "bilaterally blank pages still treated as freshly formatted");
    EXPECT(Vcb.LogFileDirty == FALSE, "blank pair not dirty");
    EXPECT(Vcb.LogFileVersionUnsupported == FALSE,
           "blank pair carries no version gate");
    EXPECT(Vcb.LogFileMajorVersion == 0 && Vcb.LogFileMinorVersion == 0,
           "blank pair version stays zero");
}

static void TestTornBackupUnchanged(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    BuildPair(&Vcb, Pages, TRUE, 0);

    /* Flip one byte inside the backup's restart AREA (offset 0x40..) —
     * parses fine on its own, but the byte-agreement check must trip.
     * 0x41 is CurrentLsn's second byte, safely off the sector tail. */
    Pages[PAGE_BYTES + 0x41] ^= 0x5A;

    Status = NtfsLfsEvaluateRestartPair(&Vcb, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_LOG_FILE_FULL,
           "torn backup keeps today's dirty verdict");
    EXPECT(Vcb.LogFileDirty == TRUE, "torn backup marked dirty");
    EXPECT(Vcb.LogFileMajorVersion == 1,
           "version captured from the valid primary");
    EXPECT(Vcb.LogFileVersionUnsupported == FALSE,
           "1.x primary raises no version gate");
}

static void TestNullArgs(void)
{
    NTFS_VCB Vcb;
    static UCHAR Pages[2 * PAGE_BYTES];
    NTSTATUS Status;

    InitVcb(&Vcb);
    BuildPair(&Vcb, Pages, TRUE, 0);

    Status = NtfsLfsEvaluateRestartPair(NULL, Pages, PAGE_BYTES);
    EXPECT(Status == STATUS_INVALID_PARAMETER, "null Vcb rejected");
    Status = NtfsLfsEvaluateRestartPair(&Vcb, NULL, PAGE_BYTES);
    EXPECT(Status == STATUS_INVALID_PARAMETER, "null Pages rejected");
}

int main(void)
{
    TestClean10Writable();
    TestClean1xWritable();
    TestClean20ReadOnly();
    TestDirty20StaysDirty();
    TestCorruptPrimaryUnchanged();
    TestBlankPairUnchanged();
    TestTornBackupUnchanged();
    TestNullArgs();

    if (g_failures == 0)
    {
        printf("PASS: NtfsLfsEvaluateRestartPair version gate "
               "(LFS 2.0 read-only interop)\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_failures);
    return 1;
}
