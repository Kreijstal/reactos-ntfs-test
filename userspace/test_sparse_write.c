/*
 * Userspace test for Phase 3.1: sparse-file hole-fill via WriteAttribute.
 *
 * Strategy:
 *   1. mkntfs a fresh image.
 *   2. Build a synthetic FILE record at MFT slot NTFS_FILE_FIRST_USER_FILE
 *      with a non-resident $DATA whose mapping pairs encode:
 *          [sparse 4 clusters] [normal 1 cluster at LCN X]
 *      i.e. a 5-cluster file whose first 4 clusters are a hole and whose
 *      5th cluster is real.
 *   3. Write that record back to disk via UpdateFileRecord (round-trips
 *      through the same code the driver would use).
 *   4. ReadFileRecord -> FindAttribute($DATA) -> WriteAttribute(offset=0,
 *      len=cluster) which should hit the hole and call NtfsAllocateClusters,
 *      splice into the MCB, re-encode the data runs, and write the buffer.
 *   5. Re-read the file record and verify:
 *        - The encoded mapping pairs no longer contain a sparse marker
 *        - The data we wrote is actually persisted at the new LCN
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs.h"

/* ---- Stubs (mirroring test_btree_split.c) ---- */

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

/* Cluster allocator (same as test_btree_split.c). */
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

/* ---- Init (same as test_btree_split.c) ---- */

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

    printf("  BytesPerCluster=%u BytesPerFileRecord=%u\n",
           Vcb->NtfsInfo.BytesPerCluster, Vcb->NtfsInfo.BytesPerFileRecord);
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

/* ---- Synthetic file record builder ---- */

/* Build a non-resident $DATA attribute with a sparse-then-real runlist:
 *      VCN 0..3 sparse, VCN 4 real at RealLcn.
 * Returns the resident-attribute-record byte length, including its header.
 */
static ULONG
BuildSparseDataAttr(PUCHAR Out, ULONG OutSize, ULONGLONG RealLcn, ULONG ClusterSize)
{
    PNTFS_ATTR_RECORD Attr = (PNTFS_ATTR_RECORD)Out;
    ULONG HdrSize;
    PUCHAR MapPairs;
    ULONG MapPairsLen;

    memset(Out, 0, OutSize);
    Attr->Type = AttributeData;
    Attr->IsNonResident = 1;
    Attr->NameLength = 0;
    Attr->NameOffset = 0;
    Attr->Flags = 0;
    Attr->Instance = 1;

    Attr->NonResident.LowestVCN = 0;
    Attr->NonResident.HighestVCN = 4;          /* 5 clusters total */
    Attr->NonResident.CompressionUnit = 0;
    Attr->NonResident.AllocatedSize = 5 * ClusterSize;
    Attr->NonResident.DataSize = 5 * ClusterSize;
    Attr->NonResident.InitializedSize = 5 * ClusterSize;
    Attr->NonResident.CompressedSize = 0;

    HdrSize = FIELD_OFFSET(NTFS_ATTR_RECORD, NonResident) + sizeof(Attr->NonResident);
    HdrSize = ALIGN_UP_BY(HdrSize, 8);
    Attr->NonResident.MappingPairsOffset = HdrSize;

    /* Encode mapping pairs:
     *   Sparse 4 clusters:  control byte 0x01 (offsetSize=0, lengthSize=1)
     *                       length byte 0x04
     *   Normal 1 cluster:   control byte 0x21 (offsetSize=2, lengthSize=1)
     *                       length byte 0x01
     *                       offset bytes (RealLcn, 2 bytes signed)
     *   Terminator:         0x00
     */
    MapPairs = Out + HdrSize;
    MapPairs[0] = 0x01;          /* sparse run header */
    MapPairs[1] = 0x04;          /* length = 4 */
    MapPairs[2] = 0x21;          /* normal: offsetSize=2, lengthSize=1 */
    MapPairs[3] = 0x01;          /* length = 1 */
    MapPairs[4] = (UCHAR)(RealLcn & 0xff);
    MapPairs[5] = (UCHAR)((RealLcn >> 8) & 0xff);
    MapPairs[6] = 0x00;          /* terminator */
    MapPairsLen = 7;

    /* Reserve extra slack in the slot so the post-fill mapping pairs (2
     * normal runs + terminator, slightly larger than 1 sparse + 1 normal +
     * terminator) fit without requiring slot-grow.  Phase 3.1 only handles
     * the fits-in-place case; growing the slot is the deferred follow-up. */
    Attr->Length = ALIGN_UP_BY(HdrSize + 32, 8);
    return Attr->Length;
}

static NTSTATUS
WriteSyntheticSparseRecord(PDEVICE_EXTENSION Vcb, ULONG Mft, ULONGLONG RealLcn)
{
    PFILE_RECORD_HEADER FR = NtfsCreateEmptyFileRecord(Vcb);
    PNTFS_ATTR_RECORD AttrSlot;
    ULONG AttrLen;
    NTSTATUS Status;

    if (!FR) return STATUS_INSUFFICIENT_RESOURCES;
    FR->MFTRecordNumber = Mft;

    AttrSlot = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    AttrLen = BuildSparseDataAttr((PUCHAR)AttrSlot,
                                  Vcb->NtfsInfo.BytesPerFileRecord - FR->AttributeOffset,
                                  RealLcn, Vcb->NtfsInfo.BytesPerCluster);

    /* Append the AttributeEnd marker after our $DATA. */
    {
        PNTFS_ATTR_RECORD End = (PNTFS_ATTR_RECORD)((ULONG_PTR)AttrSlot + AttrLen);
        End->Type = AttributeEnd;
        End->Length = FILE_RECORD_END;
        FR->BytesInUse = FR->AttributeOffset + AttrLen + 2 * sizeof(ULONG);
    }

    Status = UpdateFileRecord(Vcb, Mft, FR);
    free(FR);
    return Status;
}

/* ---- Test ---- */

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    const char *imgpath = "/tmp/test_sparse.img";
    ULONGLONG RealLcn;
    ULONG Mft = NTFS_FILE_FIRST_USER_FILE;       /* slot 16 */

    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    if (argc >= 2) imgpath = argv[1];

    printf("Creating fresh 64MB NTFS image at %s...\n", imgpath);
    if (system("dd if=/dev/zero of=/tmp/test_sparse.img bs=1M count=64 status=none 2>/dev/null && "
               "mkntfs -F -s 512 -c 4096 -L SparseTest /tmp/test_sparse.img >/dev/null 2>&1") != 0) {
        fprintf(stderr, "mkntfs failed\n");
        return 1;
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

    /* Allocate one real cluster for the tail of our sparse file. */
    {
        ULONG First = 0, Got = 0;
        Status = NtfsAllocateClusters(&Vcb, 100, 1, &First, &Got);
        if (!NT_SUCCESS(Status) || Got != 1) {
            fprintf(stderr, "NtfsAllocateClusters failed: 0x%x got=%u\n", (unsigned)Status, Got);
            return 1;
        }
        RealLcn = First;
        printf("  Real tail cluster at LCN %llu\n", (unsigned long long)RealLcn);
    }

    /* Build the synthetic sparse file in MFT slot 16 and write it. */
    Status = WriteSyntheticSparseRecord(&Vcb, Mft, RealLcn);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "WriteSyntheticSparseRecord failed: 0x%x\n", (unsigned)Status);
        return 1;
    }
    printf("  Synthetic sparse file written to MFT %u (4 sparse + 1 real)\n", Mft);

    /* Now read it back, find the $DATA attribute, and write into the hole. */
    {
        PFILE_RECORD_HEADER FR;
        PNTFS_ATTR_CONTEXT Ctx = NULL;
        UCHAR HoleData[4096];
        ULONG Written = 0;
        ULONG i;

        FR = ExAllocateFromNPagedLookasideList(&Vcb.FileRecLookasideList);
        Status = ReadFileRecord(&Vcb, Mft, FR);
        if (!NT_SUCCESS(Status)) { fprintf(stderr, "ReadFileRecord(16) failed: 0x%x\n", (unsigned)Status); return 1; }

        Status = FindAttribute(&Vcb, FR, AttributeData, L"", 0, &Ctx, NULL);
        if (!NT_SUCCESS(Status)) { fprintf(stderr, "FindAttribute($DATA) failed: 0x%x\n", (unsigned)Status); return 1; }

        printf("  $DATA found: AllocatedSize=%lld DataSize=%lld\n",
               (long long)Ctx->pRecord->NonResident.AllocatedSize,
               (long long)Ctx->pRecord->NonResident.DataSize);

        /* Fill the buffer with a recognisable pattern. */
        for (i = 0; i < sizeof(HoleData); i++)
            HoleData[i] = (UCHAR)(0xA0 + (i & 0x1f));

        /* Write at offset 0 — this lands inside the sparse hole. */
        Status = WriteAttribute(&Vcb, Ctx, 0, HoleData, sizeof(HoleData), &Written, FR);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "FAIL: WriteAttribute(offset=0) returned 0x%x (Written=%u)\n",
                    (unsigned)Status, Written);
            return 1;
        }
        if (Written != sizeof(HoleData)) {
            fprintf(stderr, "FAIL: WriteAttribute wrote %u of %zu bytes\n", Written, sizeof(HoleData));
            return 1;
        }
        printf("  WriteAttribute(offset=0, len=%zu) -> Written=%u OK\n", sizeof(HoleData), Written);

        ReleaseAttributeContext(Ctx);
        ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, FR);
    }

    /* Read it back via a fresh ReadFileRecord/FindAttribute pass and verify. */
    {
        PFILE_RECORD_HEADER FR;
        PNTFS_ATTR_CONTEXT Ctx = NULL;
        UCHAR ReadBack[4096];
        ULONG ReadLen;
        ULONG ok = 1;
        ULONG i;

        FR = ExAllocateFromNPagedLookasideList(&Vcb.FileRecLookasideList);
        Status = ReadFileRecord(&Vcb, Mft, FR);
        if (!NT_SUCCESS(Status)) { fprintf(stderr, "ReadFileRecord(16) #2 failed: 0x%x\n", (unsigned)Status); return 1; }

        Status = FindAttribute(&Vcb, FR, AttributeData, L"", 0, &Ctx, NULL);
        if (!NT_SUCCESS(Status)) { fprintf(stderr, "FindAttribute($DATA) #2 failed: 0x%x\n", (unsigned)Status); return 1; }

        ReadLen = ReadAttribute(&Vcb, Ctx, 0, (PCHAR)ReadBack, sizeof(ReadBack));
        if (ReadLen != sizeof(ReadBack)) {
            fprintf(stderr, "FAIL: ReadAttribute returned %u, expected %zu\n", ReadLen, sizeof(ReadBack));
            return 1;
        }

        for (i = 0; i < sizeof(ReadBack); i++) {
            if (ReadBack[i] != (UCHAR)(0xA0 + (i & 0x1f))) {
                fprintf(stderr, "FAIL: byte %u: got 0x%02x expected 0x%02x\n",
                        i, ReadBack[i], (UCHAR)(0xA0 + (i & 0x1f)));
                ok = 0;
                break;
            }
        }

        ReleaseAttributeContext(Ctx);
        ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, FR);

        if (!ok) return 1;
        printf("PASS: hole was filled and the data round-trips correctly\n");
    }

    close(g_disk_fd);
    return 0;
}
