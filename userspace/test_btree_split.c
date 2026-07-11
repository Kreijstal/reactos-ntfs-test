/*
 * Userspace test: create many files in a directory to trigger B-tree splits,
 * then verify all files can be found via NtfsFindMftRecord.
 *
 * Usage: ./test_btree_split [image.img]
 * If no image given, creates a fresh 64MB NTFS image with mkntfs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

#include "ntfs.h"

/* ---- Stubs (same as ntfs_test.c) ---- */

static int g_disk_fd = -1;
static int g_readonly = 0;

static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                      ULONG Length, ULONG SectorSize, PUCHAR Buffer, BOOLEAN Override)
{
    (void)DeviceObject; (void)SectorSize; (void)Override;
    if (g_disk_fd < 0) return STATUS_UNSUCCESSFUL;
    ssize_t r = pread(g_disk_fd, Buffer, Length, StartingOffset);
    if (r < 0) return STATUS_UNSUCCESSFUL;
    if ((ULONG)r < Length) return STATUS_END_OF_FILE;
    return STATUS_SUCCESS;
}

NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                       ULONG Length, ULONG SectorSize, const PUCHAR Buffer)
{
    (void)DeviceObject; (void)SectorSize;
    if (g_disk_fd < 0 || g_readonly) return STATUS_MEDIA_WRITE_PROTECTED;
    ssize_t w = pwrite(g_disk_fd, Buffer, Length, StartingOffset);
    if (w < 0) return STATUS_UNSUCCESSFUL;
    if ((ULONG)w < Length) return STATUS_UNSUCCESSFUL;
    return STATUS_SUCCESS;
}

NTSTATUS NtfsReadDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, PUCHAR Buf)
{ (void)Vcb; return NtfsReadDisk(NULL, Off, Len, 512, Buf, FALSE); }

NTSTATUS NtfsWriteDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, const PUCHAR Buf)
{ (void)Vcb; return NtfsWriteDisk(NULL, Off, Len, 512, Buf); }

NTSTATUS NtfsReadSectors(PDEVICE_OBJECT DevObj, ULONG Sec, ULONG Cnt, ULONG SzSec, PUCHAR Buf, BOOLEAN Ov)
{ return NtfsReadDisk(DevObj, (LONGLONG)Sec * SzSec, Cnt * SzSec, SzSec, Buf, Ov); }

/* Mirrors the real NtfsCreateEmptyFileRecord() from create.c — without these
 * field initializations the buffer is all zeros and AddFixupArray underflows
 * UsaCount on a freshly-allocated BlankFileRecord (e.g. inside IncreaseMftSize). */
PFILE_RECORD_HEADER NtfsCreateEmptyFileRecord(PDEVICE_EXTENSION Vcb)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_RECORD NextAttribute;

    FileRecord = (PFILE_RECORD_HEADER)calloc(1, Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord)
        return NULL;

    FileRecord->Ntfs.Type = NRH_FILE_TYPE;
    FileRecord->Ntfs.UsaOffset = FIELD_OFFSET(FILE_RECORD_HEADER, MFTRecordNumber) + sizeof(ULONG);
    FileRecord->BytesAllocated = Vcb->NtfsInfo.BytesPerFileRecord;
    FileRecord->Ntfs.UsaCount = (FileRecord->BytesAllocated / Vcb->NtfsInfo.BytesPerSector) + 1;
    FileRecord->SequenceNumber = 1;
    FileRecord->AttributeOffset = FileRecord->Ntfs.UsaOffset + (2 * FileRecord->Ntfs.UsaCount);
    FileRecord->AttributeOffset = ALIGN_UP_BY(FileRecord->AttributeOffset, ATTR_RECORD_ALIGNMENT);
    FileRecord->Flags = FRH_IN_USE;
    FileRecord->BytesInUse = FileRecord->AttributeOffset + sizeof(ULONG) * 2;

    NextAttribute = (PNTFS_ATTR_RECORD)((ULONG_PTR)FileRecord + FileRecord->AttributeOffset);
    NextAttribute->Type = AttributeEnd;
    NextAttribute->Length = FILE_RECORD_END;

    return FileRecord;
}

#ifndef STATUS_DISK_FULL
#define STATUS_DISK_FULL ((NTSTATUS)0xC000007FL)
#endif

/* Simple cluster allocator: reads $Bitmap (MFT 6), finds free clusters, marks used, writes back */
NTSTATUS NtfsAllocateClusters(PDEVICE_EXTENSION DeviceExt, ULONG FirstDesiredCluster,
                              ULONG DesiredClusters, PULONG FirstAssignedCluster,
                              PULONG AssignedClusters)
{
    PFILE_RECORD_HEADER BitmapRecord;
    PNTFS_ATTR_CONTEXT DataContext;
    NTSTATUS Status;
    ULONG BitmapDataSize, AssignedRun, LengthWritten;
    PUCHAR BitmapData;
    RTL_BITMAP Bitmap;

    BitmapRecord = ExAllocateFromNPagedLookasideList(&DeviceExt->FileRecLookasideList);
    if (!BitmapRecord) return STATUS_INSUFFICIENT_RESOURCES;

    Status = ReadFileRecord(DeviceExt, NTFS_FILE_BITMAP, BitmapRecord);
    if (!NT_SUCCESS(Status)) { ExFreeToNPagedLookasideList(&DeviceExt->FileRecLookasideList, BitmapRecord); return Status; }

    Status = FindAttribute(DeviceExt, BitmapRecord, AttributeData, L"", 0, &DataContext, NULL);
    if (!NT_SUCCESS(Status)) { ExFreeToNPagedLookasideList(&DeviceExt->FileRecLookasideList, BitmapRecord); return Status; }

    BitmapDataSize = (ULONG)AttributeDataLength(DataContext->pRecord);
    BitmapData = (PUCHAR)calloc(1, BitmapDataSize + 4);
    ReadAttribute(DeviceExt, DataContext, 0, (PCHAR)BitmapData, BitmapDataSize);

    RtlInitializeBitMap(&Bitmap, (PULONG)BitmapData, DeviceExt->NtfsInfo.ClusterCount);
    AssignedRun = RtlFindClearBitsAndSet(&Bitmap, DesiredClusters, FirstDesiredCluster);
    if (AssignedRun == 0xFFFFFFFF) {
        AssignedRun = RtlFindClearBitsAndSet(&Bitmap, 1, 0);
        if (AssignedRun == 0xFFFFFFFF) {
            free(BitmapData); ReleaseAttributeContext(DataContext);
            ExFreeToNPagedLookasideList(&DeviceExt->FileRecLookasideList, BitmapRecord);
            return STATUS_DISK_FULL;
        }
        *FirstAssignedCluster = AssignedRun;
        *AssignedClusters = 1;
    } else {
        *FirstAssignedCluster = AssignedRun;
        *AssignedClusters = DesiredClusters;
    }

    Status = WriteAttribute(DeviceExt, DataContext, 0, BitmapData, BitmapDataSize, &LengthWritten, BitmapRecord);
    free(BitmapData);
    ReleaseAttributeContext(DataContext);
    ExFreeToNPagedLookasideList(&DeviceExt->FileRecLookasideList, BitmapRecord);
    return Status;
}

ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION DeviceExt, PFILE_RECORD_HEADER FileRecord,
                          PCWSTR Stream, ULONG StreamLength, PULONGLONG AllocatedSize)
{ if (AllocatedSize) *AllocatedSize = 0; return 0; }

ULONGLONG NtfsGetFreeClusters(PDEVICE_EXTENSION DeviceExt) { return 10000; }

/* ---- Init ---- */

static NTSTATUS InitVcb(PDEVICE_EXTENSION Vcb)
{
    BOOT_SECTOR bs;
    NTSTATUS Status = NtfsReadDisk(NULL, 0, sizeof(bs), 512, (PUCHAR)&bs, FALSE);
    if (!NT_SUCCESS(Status)) return Status;
    if (memcmp(bs.OEMID, "NTFS    ", 8) != 0) return STATUS_UNSUCCESSFUL;

    Vcb->NtfsInfo.BytesPerSector = bs.BPB.BytesPerSector;
    Vcb->NtfsInfo.SectorsPerCluster = bs.BPB.SectorsPerCluster;
    Vcb->NtfsInfo.BytesPerCluster = Vcb->NtfsInfo.BytesPerSector * Vcb->NtfsInfo.SectorsPerCluster;
    Vcb->NtfsInfo.SectorCount = bs.EBPB.SectorCount;
    Vcb->NtfsInfo.ClusterCount = Vcb->NtfsInfo.SectorCount / Vcb->NtfsInfo.SectorsPerCluster;
    Vcb->NtfsInfo.MftStart.QuadPart = bs.EBPB.MftLocation * Vcb->NtfsInfo.BytesPerCluster;
    Vcb->NtfsInfo.MftMirrStart.QuadPart = bs.EBPB.MftMirrLocation * Vcb->NtfsInfo.BytesPerCluster;
    if (bs.EBPB.ClustersPerMftRecord > 0)
        Vcb->NtfsInfo.BytesPerFileRecord = bs.EBPB.ClustersPerMftRecord * Vcb->NtfsInfo.BytesPerCluster;
    else
        Vcb->NtfsInfo.BytesPerFileRecord = 1 << (-bs.EBPB.ClustersPerMftRecord);
    if (bs.EBPB.ClustersPerIndexRecord > 0)
        Vcb->NtfsInfo.BytesPerIndexRecord = bs.EBPB.ClustersPerIndexRecord * Vcb->NtfsInfo.BytesPerCluster;
    else
        Vcb->NtfsInfo.BytesPerIndexRecord = 1 << (-bs.EBPB.ClustersPerIndexRecord);

    printf("  BytesPerCluster=%u BytesPerFileRecord=%u BytesPerIndexRecord=%u\n",
           Vcb->NtfsInfo.BytesPerCluster, Vcb->NtfsInfo.BytesPerFileRecord, Vcb->NtfsInfo.BytesPerIndexRecord);
    return STATUS_SUCCESS;
}

static NTSTATUS SetupMft(PDEVICE_EXTENSION Vcb)
{
    PFILE_RECORD_HEADER Mft0 = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    NTSTATUS Status = NtfsReadDisk(NULL, Vcb->NtfsInfo.MftStart.QuadPart,
                                   Vcb->NtfsInfo.BytesPerFileRecord, 512, (PUCHAR)Mft0, FALSE);
    if (!NT_SUCCESS(Status)) { free(Mft0); return Status; }
    Status = FixupUpdateSequenceArray(Vcb, &Mft0->Ntfs);
    if (!NT_SUCCESS(Status)) { free(Mft0); return Status; }
    Vcb->MasterFileTable = Mft0;
    fprintf(stderr, "[trace] SetupMft: Vcb->MasterFileTable = %p (size=%u)\n",
            Mft0, Vcb->NtfsInfo.BytesPerFileRecord);

    PNTFS_ATTR_CONTEXT MftCtx = NULL;
    Status = FindAttribute(Vcb, Mft0, AttributeData, L"", 0, &MftCtx, &Vcb->MftDataOffset);
    if (!NT_SUCCESS(Status)) { free(Mft0); return Status; }
    Vcb->MFTContext = MftCtx;
    fprintf(stderr, "[trace] SetupMft: Vcb->MftDataOffset = 0x%x\n", Vcb->MftDataOffset);
    return STATUS_SUCCESS;
}

/* ---- Test ---- */

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    const char *imgpath = NULL;
    int created_img = 0;

    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    if (argc >= 2) {
        imgpath = argv[1];
    } else {
        imgpath = "/tmp/test_btree.img";
        printf("Creating fresh 64MB NTFS image...\n");
        if (system("dd if=/dev/zero of=/tmp/test_btree.img bs=1M count=64 status=none 2>/dev/null && "
                   "mkntfs -F -s 512 -c 4096 -L BTreeTest /tmp/test_btree.img >/dev/null 2>&1") != 0) {
            fprintf(stderr, "Failed to create test image with mkntfs\n");
            return 1;
        }
        created_img = 1;
    }

    g_disk_fd = open(imgpath, O_RDWR);
    if (g_disk_fd < 0) { perror("open"); return 1; }

    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "InitVcb failed: 0x%x\n", (unsigned)Status); return 1; }

    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "SetupMft failed: 0x%x\n", (unsigned)Status); return 1; }

    printf("MFT ready. Now creating files in root directory (MFT 5)...\n");

    /* Create N files in the root directory to trigger multiple B-tree splits.
     * Default 200; override via -DNUM_FILES=N at compile time. */
    #ifndef NUM_FILES
    #define NUM_FILES 200
    #endif
    WCHAR names[NUM_FILES][32];
    int i;
    int create_failures = 0;

    for (i = 0; i < NUM_FILES; i++) {
        /* Generate a filename like "testfile_000.dat"
         * Can't use swprintf with -fshort-wchar (glibc uses 4-byte wchar_t internally).
         * Build the WCHAR string manually. */
        {
            char ascii[32];
            int len, j;
            snprintf(ascii, sizeof(ascii), "testfile_%03d.dat", i);
            len = strlen(ascii);
            for (j = 0; j < len && j < 31; j++)
                names[i][j] = (WCHAR)ascii[j];
            names[i][j] = 0;
        }

        /* Build a FILENAME_ATTRIBUTE with enough room for the name */
        ULONG nameLen = _ntfs_wcslen(names[i]);
        ULONG fnSize = FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + nameLen * sizeof(WCHAR);
        PFILENAME_ATTRIBUTE fnAttr = (PFILENAME_ATTRIBUTE)calloc(1, fnSize);
        fnAttr->DirectoryFileReferenceNumber = 5; /* root dir */
        fnAttr->NameLength = nameLen;
        fnAttr->NameType = NTFS_FILE_NAME_WIN32;
        memcpy(fnAttr->Name, names[i], nameLen * sizeof(WCHAR));

        /* We use a fake MFT reference (100 + i) since we're only testing the index */
        ULONGLONG fakeRef = 100 + i;

        Status = NtfsAddFilenameToDirectory(&Vcb, 5, fakeRef, fnAttr, FALSE);
        free(fnAttr);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: NtfsAddFilenameToDirectory('%ls') = 0x%x\n",
                    names[i], (unsigned)Status);
            create_failures++;
            if (create_failures > 3) break;
        } else if (i % 50 == 0) {
            printf("  Created %d files...\n", i + 1);
        }
    }

    if (create_failures > 0) {
        printf("FAILED: %d files could not be created\n", create_failures);
        close(g_disk_fd);
        return 1;
    }

    printf("All %d files created. Now verifying lookups...\n", NUM_FILES);

    /* Verify: look up each file via NtfsFindMftRecord */
    int lookup_failures = 0;
    for (i = 0; i < NUM_FILES; i++) {
        UNICODE_STRING searchName;
        searchName.Buffer = names[i];
        searchName.Length = _ntfs_wcslen(names[i]) * sizeof(WCHAR);
        searchName.MaximumLength = searchName.Length;

        ULONG firstEntry = 0;
        ULONGLONG foundMft = 0;
        Status = NtfsFindMftRecord(&Vcb, 5, &searchName, &firstEntry, FALSE, FALSE, &foundMft, NULL);
        if (!NT_SUCCESS(Status)) {
            char ascii_name[40];
            int k;
            for (k = 0; names[i][k] && k < 39; k++) ascii_name[k] = (char)names[i][k];
            ascii_name[k] = 0;
            printf("  LOOKUP FAIL [%d] name=%s status=0x%x\n", i, ascii_name, (unsigned)Status);
            lookup_failures++;
        }
    }

    if (lookup_failures == 0) {
        printf("PASS: All %d files found successfully!\n", NUM_FILES);
    } else {
        printf("FAIL: %d/%d lookups failed\n", lookup_failures, NUM_FILES);
    }

    close(g_disk_fd);
    return lookup_failures > 0 ? 1 : 0;
}
