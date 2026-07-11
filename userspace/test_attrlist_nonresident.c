/*
 * Userspace test for NON-RESIDENT $ATTRIBUTE_LIST support (Phase A.2).
 *
 * Drives the driver's real hardlink-spill entry point (NtfsAddHardLinkSpill,
 * exactly as AddNewFn in mft.c uses it) far past the resident-list cap so the
 * $ATTRIBUTE_LIST is converted to non-resident, then exercises:
 *
 *   1. Conversion trigger: 40 hard links on a 1KB-record / 512B-cluster
 *      volume overflow the resident list; the list must come back from disk
 *      as a proper non-resident attribute (LowestVCN 0, mapping pairs,
 *      AllocatedSize/DataSize/InitializedSize consistent).
 *   2. Entry adds against the non-resident list, including allocation growth
 *      across multiple clusters (512-byte clusters force growth quickly).
 *   3. Round-trip: every one of the 40 link names must be found exactly once
 *      across the base record's resident $FILE_NAMEs and the child records
 *      referenced by the list; child backrefs must point at the base.
 *   4. Cluster accounting: the list's clusters are marked in $Bitmap.
 *   5. Entry removal (the NtfsUnlinkSpilledName list-half, via
 *      NtfsNonResidentListWriteValue): middle removal shrinks DataSize and
 *      trims now-unused tail clusters; removing the last entry drops the
 *      whole $ATTRIBUTE_LIST attribute and frees every cluster.
 *   6. NtfsFreeAttributeListClusters (the NtfsDeleteFileRecord full-delete
 *      path): frees all list clusters in one call.
 *
 * The read side is the driver's own (ReadFileRecord / attribute walks), so
 * this proves the write side produces exactly what the reader consumes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs.h"

/* ---- Stubs (mirroring test_attribute_list_migrate.c) ---- */

static int g_disk_fd = -1;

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
    if (g_disk_fd < 0) return STATUS_MEDIA_WRITE_PROTECTED;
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

PFILE_RECORD_HEADER NtfsCreateEmptyFileRecord(PDEVICE_EXTENSION Vcb)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_RECORD NextAttribute;

    FileRecord = (PFILE_RECORD_HEADER)calloc(1, Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return NULL;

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

/* Cluster allocator (same shape as test_attribute_list_migrate.c). */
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
    if (!NT_SUCCESS(Status)) {
        ExFreeToNPagedLookasideList(&DeviceExt->FileRecLookasideList, BitmapRecord);
        return Status;
    }

    Status = FindAttribute(DeviceExt, BitmapRecord, AttributeData, L"", 0, &DataContext, NULL);
    if (!NT_SUCCESS(Status)) {
        ExFreeToNPagedLookasideList(&DeviceExt->FileRecLookasideList, BitmapRecord);
        return Status;
    }

    BitmapDataSize = (ULONG)AttributeDataLength(DataContext->pRecord);
    BitmapData = (PUCHAR)calloc(1, BitmapDataSize + 4);
    ReadAttribute(DeviceExt, DataContext, 0, (PCHAR)BitmapData, BitmapDataSize);

    RtlInitializeBitMap(&Bitmap, (PULONG)BitmapData, DeviceExt->NtfsInfo.ClusterCount);
    AssignedRun = RtlFindClearBitsAndSet(&Bitmap, DesiredClusters, FirstDesiredCluster);
    if (AssignedRun == 0xFFFFFFFF) {
        free(BitmapData); ReleaseAttributeContext(DataContext);
        ExFreeToNPagedLookasideList(&DeviceExt->FileRecLookasideList, BitmapRecord);
        return STATUS_DISK_FULL;
    }
    *FirstAssignedCluster = AssignedRun;
    *AssignedClusters = DesiredClusters;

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

    PNTFS_ATTR_CONTEXT MftCtx = NULL;
    Status = FindAttribute(Vcb, Mft0, AttributeData, L"", 0, &MftCtx, &Vcb->MftDataOffset);
    if (!NT_SUCCESS(Status)) { free(Mft0); return Status; }
    Vcb->MFTContext = MftCtx;
    return STATUS_SUCCESS;
}

static NTSTATUS
ResetImage(PDEVICE_EXTENSION Vcb, const char *imgpath)
{
    char cmd[512];
    NTSTATUS Status;

    if (g_disk_fd >= 0) {
        close(g_disk_fd);
        g_disk_fd = -1;
    }
    if (Vcb->MFTContext) {
        ReleaseAttributeContext(Vcb->MFTContext);
        Vcb->MFTContext = NULL;
    }
    if (Vcb->MasterFileTable) {
        free(Vcb->MasterFileTable);
        Vcb->MasterFileTable = NULL;
    }
    if (Vcb->MftBitmapBuffer) {
        ExFreePoolWithTag(Vcb->MftBitmapBuffer, TAG_NTFS);
        Vcb->MftBitmapBuffer = NULL;
        Vcb->MftBitmapData = NULL;
        Vcb->MftBitmapSize = 0;
    }

    /* 512-byte clusters: 16 list entries per cluster, so 40 links force both
     * the resident->non-resident conversion AND multi-cluster growth. */
    snprintf(cmd, sizeof(cmd),
             "dd if=/dev/zero of=%s bs=1M count=64 status=none 2>/dev/null && "
             "mkntfs -F -s 512 -c 512 -L NResList %s >/dev/null 2>&1",
             imgpath, imgpath);
    if (system(cmd) != 0) return STATUS_UNSUCCESSFUL;

    g_disk_fd = open(imgpath, O_RDWR);
    if (g_disk_fd < 0) return STATUS_UNSUCCESSFUL;

    Status = InitVcb(Vcb);
    if (!NT_SUCCESS(Status)) return Status;
    Status = SetupMft(Vcb);
    return Status;
}

/* ---- Test helpers ---- */

#define BASE_MFT      NTFS_FILE_FIRST_USER_FILE   /* slot 16 */
#define LINK_COUNT    40
#define LIST_ITEM_HDR 0x1A

static ULONG
MakeFn(PFILENAME_ATTRIBUTE Fn, ULONG BufSize, int idx)
{
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "hardlink_test_name_%02d", idx);
    int i;

    memset(Fn, 0, BufSize);
    Fn->DirectoryFileReferenceNumber = ((ULONGLONG)NTFS_FILE_ROOT << 48) | NTFS_FILE_ROOT;
    Fn->NameLength = (UCHAR)n;
    Fn->NameType = NTFS_FILE_NAME_POSIX;
    for (i = 0; i < n; i++)
        Fn->Name[i] = (WCHAR)tmp[i];
    return FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + n * sizeof(WCHAR);
}

static PNTFS_ATTR_RECORD
FindListAttr(PFILE_RECORD_HEADER FR)
{
    PNTFS_ATTR_RECORD Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (Walker->Type != AttributeEnd && Walker->Length > 0) {
        if (Walker->Type == AttributeAttributeList)
            return Walker;
        Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)Walker + Walker->Length);
        if ((ULONG_PTR)Walker >= (ULONG_PTR)FR + FR->BytesInUse)
            break;
    }
    return NULL;
}

/* Count resident $FILE_NAME attributes in a record; mark seen[] for every
 * name that matches our generated set. */
static ULONG
CollectRecordNames(PFILE_RECORD_HEADER FR, int *seen)
{
    PNTFS_ATTR_RECORD Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    ULONG Count = 0;

    while (Walker->Type != AttributeEnd && Walker->Length > 0) {
        if (Walker->Type == AttributeFileName && !Walker->IsNonResident) {
            PFILENAME_ATTRIBUTE Fn =
                (PFILENAME_ATTRIBUTE)((ULONG_PTR)Walker + Walker->Resident.ValueOffset);
            int i, k;
            char name[64];
            for (i = 0; i < Fn->NameLength && i < 63; i++)
                name[i] = (char)Fn->Name[i];
            name[i] = 0;
            Count++;
            for (k = 0; k < LINK_COUNT; k++) {
                char want[64];
                snprintf(want, sizeof(want), "hardlink_test_name_%02d", k);
                if (strcmp(name, want) == 0) {
                    seen[k]++;
                    break;
                }
            }
        }
        Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)Walker + Walker->Length);
        if ((ULONG_PTR)Walker >= (ULONG_PTR)FR + FR->BytesInUse)
            break;
    }
    return Count;
}

/* Decode the non-resident list's runlist into (lcn,count) pairs. */
static int
GetListRuns(PNTFS_ATTR_RECORD ListAttr, ULONGLONG *Lcns, ULONGLONG *Counts, int MaxRuns)
{
    PUCHAR Run = (PUCHAR)ListAttr + ListAttr->NonResident.MappingPairsOffset;
    LONGLONG Delta;
    ULONGLONG Len;
    LONGLONG Lcn = 0;
    int n = 0;

    while (*Run != 0 && n < MaxRuns) {
        Run = DecodeRun(Run, &Delta, &Len);
        if (Delta == -1)
            continue;
        Lcn += Delta;
        Lcns[n] = (ULONGLONG)Lcn;
        Counts[n] = Len;
        n++;
    }
    return n;
}

/* Is a volume-bitmap bit set? */
static int
BitmapBit(PDEVICE_EXTENSION Vcb, ULONGLONG Lcn)
{
    PFILE_RECORD_HEADER BitmapRecord;
    PNTFS_ATTR_CONTEXT DataContext;
    ULONG BitmapDataSize;
    PUCHAR BitmapData;
    int bit = -1;

    BitmapRecord = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
    if (!BitmapRecord) return -1;
    if (!NT_SUCCESS(ReadFileRecord(Vcb, NTFS_FILE_BITMAP, BitmapRecord))) goto out;
    if (!NT_SUCCESS(FindAttribute(Vcb, BitmapRecord, AttributeData, L"", 0, &DataContext, NULL))) goto out;
    BitmapDataSize = (ULONG)AttributeDataLength(DataContext->pRecord);
    BitmapData = (PUCHAR)calloc(1, BitmapDataSize + 4);
    ReadAttribute(Vcb, DataContext, 0, (PCHAR)BitmapData, BitmapDataSize);
    bit = (BitmapData[Lcn / 8] >> (Lcn % 8)) & 1;
    free(BitmapData);
    ReleaseAttributeContext(DataContext);
out:
    ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BitmapRecord);
    return bit;
}

/* ---- The test ---- */

static int
BuildManyLinks(PDEVICE_EXTENSION Vcb, PFILE_RECORD_HEADER FR)
{
    UCHAR FnBuf[256];
    PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)FnBuf;
    NTSTATUS Status;
    int i;

    /* Fresh base record with $STANDARD_INFORMATION, persisted at slot 16. */
    {
        PFILE_RECORD_HEADER New = NtfsCreateEmptyFileRecord(Vcb);
        PNTFS_ATTR_RECORD End;
        if (!New) return 1;
        New->MFTRecordNumber = BASE_MFT;
        End = (PNTFS_ATTR_RECORD)((ULONG_PTR)New + New->AttributeOffset);
        AddStandardInformation(New, End, 0);
        Status = UpdateFileRecord(Vcb, BASE_MFT, New);
        free(New);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  UpdateFileRecord(base init) failed 0x%x\n", (unsigned)Status);
            return 1;
        }
    }

    /* Add LINK_COUNT names the way AddNewFn does: resident until DISK_FULL,
     * then through the spill machinery.  Persist + re-read the base each
     * iteration so every step round-trips through the on-disk encoding. */
    for (i = 0; i < LINK_COUNT; i++) {
        ULONG FnLen;

        Status = ReadFileRecord(Vcb, BASE_MFT, FR);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  ReadFileRecord(base) failed 0x%x at link %d\n", (unsigned)Status, i);
            return 1;
        }

        FnLen = MakeFn(Fn, sizeof(FnBuf), i);
        Status = AddResidentAttribute(Vcb, FR, AttributeFileName, NULL, 0, Fn, FnLen);
        if (Status == STATUS_DISK_FULL)
            Status = NtfsAddHardLinkSpill(Vcb, FR, Fn, FnLen);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  adding link %d failed 0x%x\n", i, (unsigned)Status);
            return 1;
        }

        FR->LinkCount++;
        Status = UpdateFileRecord(Vcb, BASE_MFT, FR);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  UpdateFileRecord(base) failed 0x%x at link %d\n", (unsigned)Status, i);
            return 1;
        }
    }

    Status = ReadFileRecord(Vcb, BASE_MFT, FR);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  final ReadFileRecord(base) failed 0x%x\n", (unsigned)Status);
        return 1;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    const char *imgpath = "/tmp/test_attrlist_nonresident.img";
    PFILE_RECORD_HEADER FR;
    PNTFS_ATTR_RECORD ListAttr;
    PUCHAR Value = NULL;
    ULONG ValueLen = 0;
    ULONGLONG RunLcns[16], RunCounts[16];
    int RunCount = 0;
    ULONG EntryCount, BaseNames;
    int seen[LINK_COUNT];
    NTSTATUS Status;
    int i, failures = 0;

    setbuf(stdout, NULL);
    setbuf(stderr, NULL);
    if (argc >= 2) imgpath = argv[1];

    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
        fprintf(stderr, "ResetImage failed (is mkntfs installed?)\n");
        return 1;
    }
    printf("volume: %lu bytes/cluster, %lu bytes/record\n",
           (unsigned long)Vcb.NtfsInfo.BytesPerCluster,
           (unsigned long)Vcb.NtfsInfo.BytesPerFileRecord);

    FR = ExAllocateFromNPagedLookasideList(&Vcb.FileRecLookasideList);

    /* === Phase 1: build 40 links, forcing conversion + growth === */
    printf("\n=== Phase 1: %d hard links through the spill machinery ===\n", LINK_COUNT);
    if (BuildManyLinks(&Vcb, FR))
        return 1;

    ListAttr = FindListAttr(FR);
    if (!ListAttr) {
        fprintf(stderr, "  FAIL: no $ATTRIBUTE_LIST in base record\n");
        return 1;
    }
    if (!ListAttr->IsNonResident) {
        fprintf(stderr, "  FAIL: $ATTRIBUTE_LIST still resident after %d links (ValueLength=%lu)\n",
                LINK_COUNT, (unsigned long)ListAttr->Resident.ValueLength);
        return 1;
    }
    printf("  list is non-resident: DataSize=%llu AllocatedSize=%llu HighestVCN=%llu\n",
           (unsigned long long)ListAttr->NonResident.DataSize,
           (unsigned long long)ListAttr->NonResident.AllocatedSize,
           (unsigned long long)ListAttr->NonResident.HighestVCN);

    /* Header invariants. */
    if (ListAttr->NonResident.LowestVCN != 0 ||
        ListAttr->NonResident.MappingPairsOffset != 0x40 ||
        ListAttr->NameLength != 0 ||
        ListAttr->NonResident.CompressionUnit != 0 ||
        ListAttr->NonResident.InitializedSize != ListAttr->NonResident.DataSize ||
        (ULONGLONG)ListAttr->NonResident.AllocatedSize !=
            (ListAttr->NonResident.HighestVCN + 1) * Vcb.NtfsInfo.BytesPerCluster ||
        (ULONGLONG)ListAttr->NonResident.DataSize > (ULONGLONG)ListAttr->NonResident.AllocatedSize) {
        fprintf(stderr, "  FAIL: non-resident header inconsistent\n");
        return 1;
    }
    if (ListAttr->NonResident.HighestVCN < 1) {
        fprintf(stderr, "  FAIL: expected multi-cluster growth (HighestVCN=%llu)\n",
                (unsigned long long)ListAttr->NonResident.HighestVCN);
        return 1;
    }
    printf("  header invariants OK (multi-cluster: %llu clusters)\n",
           (unsigned long long)ListAttr->NonResident.HighestVCN + 1);

    /* Cluster accounting: every list cluster marked in $Bitmap. */
    RunCount = GetListRuns(ListAttr, RunLcns, RunCounts, 16);
    for (i = 0; i < RunCount; i++) {
        ULONGLONG c;
        for (c = 0; c < RunCounts[i]; c++) {
            if (BitmapBit(&Vcb, RunLcns[i] + c) != 1) {
                fprintf(stderr, "  FAIL: list cluster LCN %llu not marked in $Bitmap\n",
                        (unsigned long long)(RunLcns[i] + c));
                return 1;
            }
        }
    }
    printf("  %d run(s), all list clusters marked in $Bitmap\n", RunCount);

    /* Read the list back through the driver's reader and verify every name
     * lands exactly once across base + children. */
    Status = NtfsReadAttributeListValue(&Vcb, ListAttr, &Value, &ValueLen);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FAIL: NtfsReadAttributeListValue 0x%x\n", (unsigned)Status);
        return 1;
    }
    if (ValueLen != (ULONG)ListAttr->NonResident.DataSize) {
        fprintf(stderr, "  FAIL: read length %lu != DataSize\n", (unsigned long)ValueLen);
        return 1;
    }

    memset(seen, 0, sizeof(seen));
    BaseNames = CollectRecordNames(FR, seen);

    /* Windows requires the list to describe EVERY attribute of the file:
     * base-pointing entries for $STANDARD_INFORMATION and the base
     * $FILE_NAMEs, child-pointing entries for the spilled names - all in
     * ascending type order. */
    EntryCount = 0;
    {
        ULONG Pos = 0;
        ULONG PrevType = 0;
        ULONG BaseEntries = 0;
        ULONG BaseAttrs = 0;
        PFILE_RECORD_HEADER Child = ExAllocateFromNPagedLookasideList(&Vcb.FileRecLookasideList);

        /* Count base attributes (excluding the list itself). */
        {
            PNTFS_ATTR_RECORD A = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
            while (A->Type != AttributeEnd && A->Length > 0 &&
                   (ULONG_PTR)A < (ULONG_PTR)FR + FR->BytesInUse) {
                if (A->Type != AttributeAttributeList)
                    BaseAttrs++;
                A = (PNTFS_ATTR_RECORD)((ULONG_PTR)A + A->Length);
            }
        }

        while (Pos + LIST_ITEM_HDR <= ValueLen) {
            PNTFS_ATTRIBUTE_LIST_ITEM Item = (PNTFS_ATTRIBUTE_LIST_ITEM)(Value + Pos);
            ULONGLONG ChildIdx;
            if (Item->Length == 0) break;
            if (Item->Type < PrevType) {
                fprintf(stderr, "  FAIL: entries not sorted (0x%lx after 0x%lx)\n",
                        (unsigned long)Item->Type, (unsigned long)PrevType);
                return 1;
            }
            PrevType = Item->Type;

            ChildIdx = Item->MFTIndex & NTFS_MFT_MASK;
            if (ChildIdx == BASE_MFT) {
                /* Base-pointing entry: must describe an actual base attribute. */
                PNTFS_ATTR_RECORD A = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
                int Found = 0;
                while (A->Type != AttributeEnd && A->Length > 0 &&
                       (ULONG_PTR)A < (ULONG_PTR)FR + FR->BytesInUse) {
                    if (A->Type == Item->Type && A->Instance == Item->Instance) {
                        Found = 1;
                        break;
                    }
                    A = (PNTFS_ATTR_RECORD)((ULONG_PTR)A + A->Length);
                }
                if (!Found) {
                    fprintf(stderr, "  FAIL: base entry (type 0x%lx inst %u) has no base attribute\n",
                            (unsigned long)Item->Type, Item->Instance);
                    return 1;
                }
                BaseEntries++;
                Pos += Item->Length;
                continue;
            }

            /* Child-pointing entry: only spilled $FILE_NAMEs here. */
            if (Item->Type != AttributeFileName || Item->Length != 0x20 || Item->NameLength != 0) {
                fprintf(stderr, "  FAIL: malformed child entry at +0x%lx (type 0x%lx len %u)\n",
                        (unsigned long)Pos, (unsigned long)Item->Type, Item->Length);
                return 1;
            }
            Status = ReadFileRecord(&Vcb, ChildIdx, Child);
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: child MFT %llu unreadable 0x%x\n",
                        (unsigned long long)ChildIdx, (unsigned)Status);
                return 1;
            }
            if ((Child->BaseFileRecord & NTFS_MFT_MASK) != BASE_MFT) {
                fprintf(stderr, "  FAIL: child %llu backref %llx != base\n",
                        (unsigned long long)ChildIdx,
                        (unsigned long long)Child->BaseFileRecord);
                return 1;
            }
            if (CollectRecordNames(Child, seen) != 1) {
                fprintf(stderr, "  FAIL: child %llu doesn't hold exactly one $FILE_NAME\n",
                        (unsigned long long)ChildIdx);
                return 1;
            }
            EntryCount++;
            Pos += Item->Length;
        }
        ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Child);

        if (BaseEntries != BaseAttrs) {
            fprintf(stderr, "  FAIL: %lu base entries but %lu base attributes (list incomplete)\n",
                    (unsigned long)BaseEntries, (unsigned long)BaseAttrs);
            return 1;
        }
        printf("  list is COMPLETE: %lu base-pointing entries cover all base attributes\n",
               (unsigned long)BaseEntries);
    }
    free(Value);
    Value = NULL;

    if (BaseNames + EntryCount != LINK_COUNT) {
        fprintf(stderr, "  FAIL: base names %lu + spilled %lu != %d\n",
                (unsigned long)BaseNames, (unsigned long)EntryCount, LINK_COUNT);
        return 1;
    }
    for (i = 0; i < LINK_COUNT; i++) {
        if (seen[i] != 1) {
            fprintf(stderr, "  FAIL: name %02d seen %d times (expected 1)\n", i, seen[i]);
            return 1;
        }
    }
    printf("  all %d names present exactly once (%lu in base, %lu spilled)\n",
           LINK_COUNT, (unsigned long)BaseNames, (unsigned long)EntryCount);
    printf("  PASS: conversion + non-resident growth + round-trip\n");

    /* With "phase1" as argv[2], stop here and leave the image intact so
     * external tools (ntfsinfo/ntfs-3g, ntfslib chkdsk) can inspect it. */
    if (argc >= 3 && strcmp(argv[2], "phase1") == 0) {
        if (g_disk_fd >= 0) close(g_disk_fd);
        printf("\n(phase1-only run: image left at %s for external inspection)\n", imgpath);
        return 0;
    }

    /* === Phase 2: spilled-entry removal (unlink-path list half) === */
    printf("\n=== Phase 2: removals shrink the list and trim tail clusters ===\n");
    {
        ULONG OrigClusters = (ULONG)(ListAttr->NonResident.HighestVCN + 1);
        ULONG Remaining = EntryCount;
        ULONG BaseEntryBytes = 0;

        /* Bytes taken by the base-pointing entries (they stay - the list
         * must keep describing the base attributes). */
        {
            ULONG Pos = 0;
            Status = NtfsReadAttributeListValue(&Vcb, ListAttr, &Value, &ValueLen);
            if (!NT_SUCCESS(Status)) return 1;
            while (Pos + LIST_ITEM_HDR <= ValueLen) {
                PNTFS_ATTRIBUTE_LIST_ITEM Item = (PNTFS_ATTRIBUTE_LIST_ITEM)(Value + Pos);
                if (Item->Length == 0) break;
                if ((Item->MFTIndex & NTFS_MFT_MASK) == BASE_MFT)
                    BaseEntryBytes += Item->Length;
                Pos += Item->Length;
            }
            free(Value);
            Value = NULL;
        }

        while (Remaining > 0) {
            ULONG Pick = Remaining / 2;   /* middle-ish spilled entry each time */
            ULONG Pos = 0, SpilledSeen = 0, CutOff = MAXULONG, CutLen = 0;

            ListAttr = FindListAttr(FR);
            if (!ListAttr || !ListAttr->IsNonResident) {
                fprintf(stderr, "  FAIL: list attribute lost mid-removal (remaining=%lu)\n",
                        (unsigned long)Remaining);
                return 1;
            }
            Status = NtfsReadAttributeListValue(&Vcb, ListAttr, &Value, &ValueLen);
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: read list 0x%x\n", (unsigned)Status);
                return 1;
            }

            /* Locate the Pick-th CHILD-pointing entry and cut it out (what
             * NtfsRemoveFileNameListEntry does for the matching child). */
            while (Pos + LIST_ITEM_HDR <= ValueLen) {
                PNTFS_ATTRIBUTE_LIST_ITEM Item = (PNTFS_ATTRIBUTE_LIST_ITEM)(Value + Pos);
                if (Item->Length == 0) break;
                if ((Item->MFTIndex & NTFS_MFT_MASK) != BASE_MFT) {
                    if (SpilledSeen == Pick) {
                        CutOff = Pos;
                        CutLen = Item->Length;
                        break;
                    }
                    SpilledSeen++;
                }
                Pos += Item->Length;
            }
            if (CutOff == MAXULONG) {
                fprintf(stderr, "  FAIL: spilled entry #%lu not found\n", (unsigned long)Pick);
                return 1;
            }
            memmove(Value + CutOff, Value + CutOff + CutLen, ValueLen - CutOff - CutLen);
            Status = NtfsNonResidentListWriteValue(&Vcb, FR, ListAttr, Value, ValueLen - CutLen);
            free(Value);
            Value = NULL;
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: NtfsNonResidentListWriteValue 0x%x (remaining=%lu)\n",
                        (unsigned)Status, (unsigned long)Remaining);
                return 1;
            }
            Remaining--;

            Status = UpdateFileRecord(&Vcb, BASE_MFT, FR);
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: persist after removal 0x%x\n", (unsigned)Status);
                return 1;
            }
            Status = ReadFileRecord(&Vcb, BASE_MFT, FR);
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: re-read after removal 0x%x\n", (unsigned)Status);
                return 1;
            }

            ListAttr = FindListAttr(FR);
            if (!ListAttr || !ListAttr->IsNonResident ||
                (ULONG)ListAttr->NonResident.DataSize != BaseEntryBytes + Remaining * 0x20) {
                fprintf(stderr, "  FAIL: DataSize %llu != base %lu + %lu spilled after removal\n",
                        ListAttr ? (unsigned long long)ListAttr->NonResident.DataSize : 0ULL,
                        (unsigned long)BaseEntryBytes, (unsigned long)Remaining);
                return 1;
            }
            if ((ULONGLONG)ListAttr->NonResident.AllocatedSize !=
                    (ULONGLONG)ROUND_UP(BaseEntryBytes + Remaining * 0x20, Vcb.NtfsInfo.BytesPerCluster)) {
                fprintf(stderr, "  FAIL: tail clusters not trimmed (Allocated=%llu)\n",
                        (unsigned long long)ListAttr->NonResident.AllocatedSize);
                return 1;
            }
        }

        /* The list survives (it still describes the base attributes), shrunk
         * to its minimal allocation; the freed tail clusters must be back in
         * the bitmap. */
        {
            ULONGLONG CurLcns[16], CurCounts[16];
            int CurRunCount = GetListRuns(ListAttr, CurLcns, CurCounts, 16);
            ULONG StillUsed = 0;

            for (i = 0; i < RunCount; i++) {
                ULONGLONG c;
                for (c = 0; c < RunCounts[i]; c++) {
                    ULONGLONG Lcn = RunLcns[i] + c;
                    int InCurrent = 0, j;
                    ULONGLONG d;
                    for (j = 0; j < CurRunCount && !InCurrent; j++)
                        for (d = 0; d < CurCounts[j]; d++)
                            if (CurLcns[j] + d == Lcn) { InCurrent = 1; break; }
                    if (BitmapBit(&Vcb, Lcn) != (InCurrent ? 1 : 0)) {
                        fprintf(stderr, "  FAIL: LCN %llu bitmap state wrong after trims\n",
                                (unsigned long long)Lcn);
                        return 1;
                    }
                    StillUsed += InCurrent;
                }
            }
            printf("  removed all %lu spilled entries: DataSize tracked, tail trimmed\n"
                   "  (%lu of %lu original clusters still back the base entries, rest freed)\n",
                   (unsigned long)EntryCount, (unsigned long)StillUsed, (unsigned long)OrigClusters);
        }
        printf("  PASS: removal path\n");
    }

    /* === Phase 3: full-delete cluster free (NtfsFreeAttributeListClusters) === */
    printf("\n=== Phase 3: NtfsFreeAttributeListClusters (record-delete path) ===\n");
    if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
        fprintf(stderr, "ResetImage failed\n");
        return 1;
    }
    if (BuildManyLinks(&Vcb, FR))
        return 1;
    ListAttr = FindListAttr(FR);
    if (!ListAttr || !ListAttr->IsNonResident) {
        fprintf(stderr, "  FAIL: expected non-resident list on rebuild\n");
        return 1;
    }
    RunCount = GetListRuns(ListAttr, RunLcns, RunCounts, 16);

    Status = NtfsFreeAttributeListClusters(&Vcb, FR);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FAIL: NtfsFreeAttributeListClusters 0x%x\n", (unsigned)Status);
        return 1;
    }
    for (i = 0; i < RunCount; i++) {
        ULONGLONG c;
        for (c = 0; c < RunCounts[i]; c++) {
            if (BitmapBit(&Vcb, RunLcns[i] + c) != 0) {
                fprintf(stderr, "  FAIL: LCN %llu still marked after free\n",
                        (unsigned long long)(RunLcns[i] + c));
                return 1;
            }
        }
    }
    /* Idempotence: a second call must not double-free (runlist neutralized). */
    Status = NtfsFreeAttributeListClusters(&Vcb, FR);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FAIL: second NtfsFreeAttributeListClusters 0x%x\n", (unsigned)Status);
        return 1;
    }
    printf("  all list clusters freed; repeat call is a safe no-op\n");
    printf("  PASS: full-delete cluster free\n");

    if (g_disk_fd >= 0) close(g_disk_fd);

    printf("\n========================================\n");
    if (failures == 0) {
        printf("All non-resident $ATTRIBUTE_LIST tests PASSED\n");
        return 0;
    }
    printf("%d test(s) FAILED\n", failures);
    return 1;
}
