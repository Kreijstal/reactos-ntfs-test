/*
 * Userspace regression for cross-hole sparse writes.
 *
 * We build a file whose runlist is:
 *   [real 1 cluster] [sparse 2 clusters] [real 1 cluster]
 *
 * Then we issue a write that starts near the end of the first real run and
 * continues into the sparse hole. A correct implementation must preserve the
 * untouched prefix of the first run and let the written range round-trip
 * through logical reads after the runlist is rewritten.
 *
 * At the moment this catches a bug: the write succeeds, but it overwrites the
 * beginning of the first real cluster as if the intra-run offset were lost.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs.h"

static int g_disk_fd = -1;

static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                      ULONG Length, ULONG SectorSize, PUCHAR Buffer, BOOLEAN Override)
{
    ssize_t r;

    (void)DeviceObject;
    (void)SectorSize;
    (void)Override;

    if (g_disk_fd < 0)
        return STATUS_UNSUCCESSFUL;

    r = pread(g_disk_fd, Buffer, Length, StartingOffset);
    if (r < 0)
        return STATUS_UNSUCCESSFUL;
    if ((ULONG)r < Length)
        return STATUS_END_OF_FILE;
    return STATUS_SUCCESS;
}

NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                       ULONG Length, ULONG SectorSize, const PUCHAR Buffer)
{
    ssize_t w;

    (void)DeviceObject;
    (void)SectorSize;

    if (g_disk_fd < 0)
        return STATUS_MEDIA_WRITE_PROTECTED;

    w = pwrite(g_disk_fd, Buffer, Length, StartingOffset);
    if (w < 0)
        return STATUS_UNSUCCESSFUL;
    if ((ULONG)w < Length)
        return STATUS_UNSUCCESSFUL;
    return STATUS_SUCCESS;
}

NTSTATUS NtfsReadDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, PUCHAR Buf)
{
    (void)Vcb;
    return NtfsReadDisk(NULL, Off, Len, 512, Buf, FALSE);
}

NTSTATUS NtfsWriteDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, const PUCHAR Buf)
{
    (void)Vcb;
    return NtfsWriteDisk(NULL, Off, Len, 512, Buf);
}

NTSTATUS NtfsReadSectors(PDEVICE_OBJECT DevObj, ULONG Sec, ULONG Cnt, ULONG SzSec, PUCHAR Buf, BOOLEAN Ov)
{
    return NtfsReadDisk(DevObj, (LONGLONG)Sec * SzSec, Cnt * SzSec, SzSec, Buf, Ov);
}

ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION DeviceExt, PFILE_RECORD_HEADER FileRecord,
                          PCWSTR Stream, ULONG StreamLength, PULONGLONG AllocatedSize)
{
    if (AllocatedSize)
        *AllocatedSize = 0;
    return 0;
}

static NTSTATUS InitVcb(PDEVICE_EXTENSION Vcb)
{
    BOOT_SECTOR bs;
    NTSTATUS Status;

    Status = NtfsReadDisk(NULL, 0, sizeof(bs), 512, (PUCHAR)&bs, FALSE);
    if (!NT_SUCCESS(Status))
        return Status;
    if (memcmp(bs.OEMID, "NTFS    ", 8) != 0)
        return STATUS_UNSUCCESSFUL;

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
    PFILE_RECORD_HEADER Mft0;
    PNTFS_ATTR_CONTEXT MftCtx = NULL;
    NTSTATUS Status;

    Mft0 = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    Status = NtfsReadDisk(NULL, Vcb->NtfsInfo.MftStart.QuadPart,
                          Vcb->NtfsInfo.BytesPerFileRecord, 512, (PUCHAR)Mft0, FALSE);
    if (!NT_SUCCESS(Status))
    {
        free(Mft0);
        return Status;
    }

    Status = FixupUpdateSequenceArray(Vcb, &Mft0->Ntfs);
    if (!NT_SUCCESS(Status))
    {
        free(Mft0);
        return Status;
    }

    Vcb->MasterFileTable = Mft0;
    Status = FindAttribute(Vcb, Mft0, AttributeData, L"", 0, &MftCtx, &Vcb->MftDataOffset);
    if (!NT_SUCCESS(Status))
    {
        free(Mft0);
        return Status;
    }

    Vcb->MFTContext = MftCtx;
    return STATUS_SUCCESS;
}

static ULONG
BuildCrossHoleDataAttr(PUCHAR Out, ULONG OutSize,
                       ULONGLONG FirstRealLcn, ULONGLONG SecondRealLcn,
                       ULONG ClusterSize)
{
    PNTFS_ATTR_RECORD Attr = (PNTFS_ATTR_RECORD)Out;
    ULONG HdrSize;
    PUCHAR MapPairs;

    memset(Out, 0, OutSize);
    Attr->Type = AttributeData;
    Attr->IsNonResident = 1;
    Attr->NameLength = 0;
    Attr->NameOffset = 0;
    Attr->Flags = 0;
    Attr->Instance = 1;

    Attr->NonResident.LowestVCN = 0;
    Attr->NonResident.HighestVCN = 3; /* real(1) + sparse(2) + real(1) */
    Attr->NonResident.CompressionUnit = 0;
    Attr->NonResident.AllocatedSize = 4 * ClusterSize;
    Attr->NonResident.DataSize = 4 * ClusterSize;
    Attr->NonResident.InitializedSize = 4 * ClusterSize;
    Attr->NonResident.CompressedSize = 0;

    HdrSize = FIELD_OFFSET(NTFS_ATTR_RECORD, NonResident) + sizeof(Attr->NonResident);
    HdrSize = ALIGN_UP_BY(HdrSize, 8);
    Attr->NonResident.MappingPairsOffset = HdrSize;

    /*
     * Runs:
     *   [real 1 @ FirstRealLcn]
     *   [sparse 2]
     *   [real 1 @ SecondRealLcn]
     */
    MapPairs = Out + HdrSize;
    MapPairs[0] = 0x21;
    MapPairs[1] = 0x01;
    MapPairs[2] = (UCHAR)(FirstRealLcn & 0xff);
    MapPairs[3] = (UCHAR)((FirstRealLcn >> 8) & 0xff);
    MapPairs[4] = 0x01;
    MapPairs[5] = 0x02;
    MapPairs[6] = 0x21;
    MapPairs[7] = 0x01;
    MapPairs[8] = (UCHAR)((SecondRealLcn - FirstRealLcn) & 0xff);
    MapPairs[9] = (UCHAR)(((SecondRealLcn - FirstRealLcn) >> 8) & 0xff);
    MapPairs[10] = 0x00;

    Attr->Length = ALIGN_UP_BY(HdrSize + 32, 8);
    return Attr->Length;
}

static NTSTATUS
WriteSyntheticRecord(PDEVICE_EXTENSION Vcb, ULONG Mft,
                     ULONGLONG FirstRealLcn, ULONGLONG SecondRealLcn)
{
    PFILE_RECORD_HEADER FR;
    PNTFS_ATTR_RECORD AttrSlot;
    PNTFS_ATTR_RECORD End;
    ULONG AttrLen;
    NTSTATUS Status;

    FR = NtfsCreateEmptyFileRecord(Vcb);
    if (!FR)
        return STATUS_INSUFFICIENT_RESOURCES;

    FR->MFTRecordNumber = Mft;
    AttrSlot = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    AttrLen = BuildCrossHoleDataAttr((PUCHAR)AttrSlot,
                                     Vcb->NtfsInfo.BytesPerFileRecord - FR->AttributeOffset,
                                     FirstRealLcn, SecondRealLcn,
                                     Vcb->NtfsInfo.BytesPerCluster);

    End = (PNTFS_ATTR_RECORD)((ULONG_PTR)AttrSlot + AttrLen);
    End->Type = AttributeEnd;
    End->Length = FILE_RECORD_END;
    FR->BytesInUse = FR->AttributeOffset + AttrLen + 2 * sizeof(ULONG);

    Status = UpdateFileRecord(Vcb, Mft, FR);
    free(FR);
    return Status;
}

static int VerifyZeroRange(const UCHAR *Buffer, size_t Start, size_t End)
{
    size_t i;

    for (i = Start; i < End; i++)
    {
        if (Buffer[i] != 0)
        {
            fprintf(stderr, "FAIL: expected zero at byte %zu, got 0x%02x\n", i, Buffer[i]);
            return 0;
        }
    }
    return 1;
}

static int VerifyPatternRange(const UCHAR *Buffer, size_t Start, size_t End, UCHAR Seed)
{
    size_t i;

    for (i = Start; i < End; i++)
    {
        UCHAR Expected = (UCHAR)(Seed + ((i - Start) & 0x1f));
        if (Buffer[i] != Expected)
        {
            fprintf(stderr, "FAIL: pattern mismatch at byte %zu, got 0x%02x expected 0x%02x\n",
                    i, Buffer[i], Expected);
            return 0;
        }
    }
    return 1;
}

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    const char *imgpath = "/tmp/test_sparse_cross_hole.img";
    ULONG Mft = NTFS_FILE_FIRST_USER_FILE;
    ULONGLONG FirstRealLcn, SecondRealLcn;
    ULONG First, Got;
    UCHAR WriteBuf[1024];
    UCHAR ClusterBuf[4096];
    UCHAR MappingPairs[11];
    ULONG i;

    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    if (argc >= 2)
        imgpath = argv[1];

    printf("Creating fresh 64MB NTFS image at %s...\n", imgpath);
    if (system("dd if=/dev/zero of=/tmp/test_sparse_cross_hole.img bs=1M count=64 status=none 2>/dev/null && "
               "mkntfs -F -s 512 -c 4096 -L SparseGap /tmp/test_sparse_cross_hole.img >/dev/null 2>&1") != 0)
    {
        fprintf(stderr, "mkntfs failed\n");
        return 1;
    }

    g_disk_fd = open(imgpath, O_RDWR);
    if (g_disk_fd < 0)
    {
        perror("open");
        return 1;
    }

    memset(&Vcb, 0, sizeof(Vcb));
    NtfsTestInitVcbResources(&Vcb);
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "InitVcb failed: 0x%x\n", (unsigned)Status);
        return 1;
    }
    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "SetupMft failed: 0x%x\n", (unsigned)Status);
        return 1;
    }
    /* The driver's cluster allocator works on the volume bitmap that the
     * mount (NtfsMountVolume) loads into memory */
    Status = NtfsLoadVolumeBitmap(&Vcb);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "NtfsLoadVolumeBitmap failed: 0x%x\n", (unsigned)Status);
        return 1;
    }

    First = 0;
    Got = 0;
    Status = NtfsAllocateClusters(&Vcb, 100, 1, &First, &Got);
    if (!NT_SUCCESS(Status) || Got != 1)
    {
        fprintf(stderr, "NtfsAllocateClusters(first) failed: 0x%x got=%u\n", (unsigned)Status, Got);
        return 1;
    }
    FirstRealLcn = First;

    First = 0;
    Got = 0;
    Status = NtfsAllocateClusters(&Vcb, 200, 1, &First, &Got);
    if (!NT_SUCCESS(Status) || Got != 1)
    {
        fprintf(stderr, "NtfsAllocateClusters(second) failed: 0x%x got=%u\n", (unsigned)Status, Got);
        return 1;
    }
    SecondRealLcn = First;

    printf("  Real runs at LCN %llu and %llu\n",
           (unsigned long long)FirstRealLcn, (unsigned long long)SecondRealLcn);

    Status = WriteSyntheticRecord(&Vcb, Mft, FirstRealLcn, SecondRealLcn);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "WriteSyntheticRecord failed: 0x%x\n", (unsigned)Status);
        return 1;
    }

    for (i = 0; i < sizeof(MappingPairs); i++)
        MappingPairs[i] = 0;
    BuildCrossHoleDataAttr((PUCHAR)MappingPairs, sizeof(MappingPairs), FirstRealLcn, SecondRealLcn,
                           Vcb.NtfsInfo.BytesPerCluster);

    for (i = 0; i < sizeof(WriteBuf); i++)
        WriteBuf[i] = (UCHAR)(0xC0 + (i & 0x1f));

    {
        PFILE_RECORD_HEADER FR;
        PNTFS_ATTR_CONTEXT Ctx = NULL;
        ULONG Written = 0;
        ULONG AttrOffset = 0;

        FR = ExAllocateFromNPagedLookasideList(&Vcb.FileRecLookasideList);
        Status = ReadFileRecord(&Vcb, Mft, FR);
        if (!NT_SUCCESS(Status))
        {
            fprintf(stderr, "ReadFileRecord failed: 0x%x\n", (unsigned)Status);
            return 1;
        }

        Status = FindAttribute(&Vcb, FR, AttributeData, L"", 0, &Ctx, &AttrOffset);
        if (!NT_SUCCESS(Status))
        {
            fprintf(stderr, "FindAttribute failed: 0x%x\n", (unsigned)Status);
            return 1;
        }

        Status = WriteAttribute(&Vcb, Ctx,
                                Vcb.NtfsInfo.BytesPerCluster - 512,
                                WriteBuf, sizeof(WriteBuf), &Written, FR);
        if (!NT_SUCCESS(Status))
        {
            fprintf(stderr, "FAIL: expected STATUS_SUCCESS, got 0x%x\n", (unsigned)Status);
            return 1;
        }
        if (Written != sizeof(WriteBuf))
        {
            fprintf(stderr, "FAIL: expected full write of %zu bytes, got %u\n",
                    sizeof(WriteBuf), Written);
            return 1;
        }

        ReleaseAttributeContext(Ctx);
        ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, FR);
        printf("  WriteAttribute crossed sparse hole successfully: written=%u\n", Written);
    }

    if (!NT_SUCCESS(NtfsReadDisk(NULL, FirstRealLcn * Vcb.NtfsInfo.BytesPerCluster,
                                 sizeof(ClusterBuf), 512, ClusterBuf, FALSE)))
    {
        fprintf(stderr, "FAIL: unable to read first real cluster back\n");
        return 1;
    }
    if (!VerifyZeroRange(ClusterBuf, 0, Vcb.NtfsInfo.BytesPerCluster - 512) ||
        !VerifyPatternRange(ClusterBuf, Vcb.NtfsInfo.BytesPerCluster - 512,
                            Vcb.NtfsInfo.BytesPerCluster, 0xC0))
    {
        return 1;
    }

    {
        PFILE_RECORD_HEADER FR;
        PNTFS_ATTR_RECORD Attr;
        PNTFS_ATTR_CONTEXT Ctx = NULL;
        UCHAR ReadBack[1024];
        ULONG ReadLen;

        FR = ExAllocateFromNPagedLookasideList(&Vcb.FileRecLookasideList);
        Status = ReadFileRecord(&Vcb, Mft, FR);
        if (!NT_SUCCESS(Status))
        {
            fprintf(stderr, "FAIL: second ReadFileRecord failed: 0x%x\n", (unsigned)Status);
            return 1;
        }

        Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
        if (Attr->Type != AttributeData || !Attr->IsNonResident)
        {
            fprintf(stderr, "FAIL: expected non-resident $DATA after reread\n");
            return 1;
        }

        /* The first run must still be the real cluster at FirstRealLcn.  The
         * filled hole may extend it (a cluster allocated right after it merges
         * into one run), so only its start is pinned, not its length. */
        {
            PUCHAR Pair = (PUCHAR)Attr + Attr->NonResident.MappingPairsOffset;
            ULONG LenSize = Pair[0] & 0x0f, OffSize = Pair[0] >> 4, k;
            ULONGLONG RunLen = 0;
            LONGLONG RunLcn = 0;

            for (k = 0; k < LenSize; k++)
                RunLen |= (ULONGLONG)Pair[1 + k] << (8 * k);
            for (k = 0; k < OffSize; k++)
                RunLcn |= (LONGLONG)Pair[1 + LenSize + k] << (8 * k);
            if (OffSize && (Pair[LenSize + OffSize] & 0x80))
                RunLcn -= (LONGLONG)1 << (8 * OffSize);

            if (LenSize == 0 || OffSize == 0 || RunLen == 0 ||
                (ULONGLONG)RunLcn != FirstRealLcn)
            {
                fprintf(stderr, "FAIL: persisted mapping pairs do not start with the real run at LCN %llu"
                        " (header 0x%02x, length %llu, LCN %lld)\n",
                        (unsigned long long)FirstRealLcn, Pair[0],
                        (unsigned long long)RunLen, (long long)RunLcn);
                return 1;
            }
        }

        Status = FindAttribute(&Vcb, FR, AttributeData, L"", 0, &Ctx, NULL);
        if (!NT_SUCCESS(Status))
        {
            fprintf(stderr, "FAIL: FindAttribute after reread failed: 0x%x\n", (unsigned)Status);
            return 1;
        }

        ReadLen = ReadAttribute(&Vcb, Ctx, Vcb.NtfsInfo.BytesPerCluster - 512,
                                (PCHAR)ReadBack, sizeof(ReadBack));
        if (ReadLen != sizeof(ReadBack))
        {
            fprintf(stderr, "FAIL: ReadAttribute returned %u, expected %zu\n",
                    ReadLen, sizeof(ReadBack));
            return 1;
        }
        if (!VerifyPatternRange(ReadBack, 0, sizeof(ReadBack), 0xC0))
            return 1;

        ReleaseAttributeContext(Ctx);
        ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, FR);
    }

    printf("PASS: sparse-hole cross-write round-trips through rewritten mapping pairs\n");
    close(g_disk_fd);
    return 0;
}
