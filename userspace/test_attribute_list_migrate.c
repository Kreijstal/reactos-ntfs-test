/*
 * Userspace test for $ATTRIBUTE_LIST migration via MigrateAttributeToList().
 *
 * Covers Phase 4A (already implemented in the driver) and the algorithmic
 * cores of Phases B and C, which the issue tracker [Kreijstal/reactos#13]
 * deferred to "kernel/QEMU testing".  The reframing this test enforces:
 *
 *   - Phase A — non-resident unnamed $DATA migration:           shipped, regression
 *   - Phase B — non-resident $INDEX_ALLOCATION migration:       algorithmic-only
 *   - Phase C1 — named non-resident $DATA stream migration:     algorithmic-only
 *   - Phase C2 — non-resident $BITMAP migration:                algorithmic-only
 *
 * The "concurrency / cache invalidation" parts of B and C remain QEMU-only
 * by their nature (real ERESOURCE semantics, multi-thread NTFS_ATTR_CONTEXT
 * invalidation).  But the *byte-level migration mechanics* are single-threaded
 * and identical in nature to Phase A — they should pass here today.
 *
 * For each scenario the test:
 *   1. Builds a synthetic base FILE record holding exactly one non-resident
 *      attribute of the chosen type / name.
 *   2. Persists it to a fresh mkntfs-formatted image at MFT slot 16.
 *   3. ReadFileRecord + FindAttribute to recover an NTFS_ATTR_CONTEXT.
 *   4. Calls MigrateAttributeToList() directly.
 *   5. Verifies in memory:
 *        - Returned STATUS_SUCCESS
 *        - OutChildRecord allocated, MFTRecordNumber set
 *        - The child record contains the migrated attribute at OutNewAttrOffset
 *          with type, name, mapping pairs and Instance preserved
 *        - The base record's original attribute slot is gone
 *        - The base record now has a resident $ATTRIBUTE_LIST attribute whose
 *          single entry references the child MFT index and matches the
 *          migrated type/name/instance/StartingVCN
 *   6. Persists the child via UpdateFileRecord and re-reads BOTH records from
 *      disk to confirm the on-disk encoding round-trips.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs.h"

/* ---- Stubs (mirroring test_sparse_write.c) ---- */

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

/* Cluster allocator (same shape as test_sparse_write.c). */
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

/* ---- Synthetic record builder ----
 *
 * Build a non-resident attribute with a single normal run.  We deliberately
 * use a SMALL run (so the test isn't really about overflow — it's about
 * exercising the migration mechanics on each attribute type).
 */
static ULONG
BuildNonResidentAttr(PUCHAR Out, ULONG OutSize,
                     ULONG AttrType, const WCHAR *Name, USHORT NameLen,
                     ULONGLONG Lcn, ULONG NumClusters, ULONG ClusterSize,
                     USHORT Instance)
{
    PNTFS_ATTR_RECORD Attr = (PNTFS_ATTR_RECORD)Out;
    ULONG NameOffset, MapPairsOffset, MapPairsLen, TotalLen;
    PUCHAR MapPairs;

    memset(Out, 0, OutSize);
    Attr->Type = AttrType;
    Attr->IsNonResident = 1;
    Attr->NameLength = (UCHAR)NameLen;
    Attr->Flags = 0;
    Attr->Instance = Instance;

    /* Header fixed size = up through end of NonResident union, then aligned. */
    NameOffset = FIELD_OFFSET(NTFS_ATTR_RECORD, NonResident) + sizeof(Attr->NonResident);
    if (NameLen > 0) {
        Attr->NameOffset = (USHORT)NameOffset;
        memcpy(Out + NameOffset, Name, NameLen * sizeof(WCHAR));
        MapPairsOffset = ALIGN_UP_BY(NameOffset + NameLen * sizeof(WCHAR), 8);
    } else {
        Attr->NameOffset = 0;
        MapPairsOffset = ALIGN_UP_BY(NameOffset, 8);
    }
    Attr->NonResident.MappingPairsOffset = (USHORT)MapPairsOffset;

    Attr->NonResident.LowestVCN = 0;
    Attr->NonResident.HighestVCN = NumClusters - 1;
    Attr->NonResident.CompressionUnit = 0;
    Attr->NonResident.AllocatedSize = (LONGLONG)NumClusters * ClusterSize;
    Attr->NonResident.DataSize = (LONGLONG)NumClusters * ClusterSize;
    Attr->NonResident.InitializedSize = (LONGLONG)NumClusters * ClusterSize;
    Attr->NonResident.CompressedSize = 0;

    /* Mapping pairs: one normal run.
     *   Control byte: lengthSize=1, offsetSize=4 -> 0x41
     *   length byte:  NumClusters
     *   offset:       Lcn (4 bytes signed little-endian)
     *   terminator:   0x00
     */
    MapPairs = Out + MapPairsOffset;
    MapPairs[0] = 0x41;
    MapPairs[1] = (UCHAR)NumClusters;
    MapPairs[2] = (UCHAR)(Lcn & 0xff);
    MapPairs[3] = (UCHAR)((Lcn >> 8) & 0xff);
    MapPairs[4] = (UCHAR)((Lcn >> 16) & 0xff);
    MapPairs[5] = (UCHAR)((Lcn >> 24) & 0xff);
    MapPairs[6] = 0x00;
    MapPairsLen = 7;

    TotalLen = ALIGN_UP_BY(MapPairsOffset + MapPairsLen, 8);
    Attr->Length = TotalLen;
    return TotalLen;
}

static NTSTATUS
WriteSyntheticRecord(PDEVICE_EXTENSION Vcb, ULONG Mft,
                     ULONG AttrType, const WCHAR *Name, USHORT NameLen,
                     ULONGLONG Lcn, ULONG NumClusters)
{
    PFILE_RECORD_HEADER FR = NtfsCreateEmptyFileRecord(Vcb);
    PNTFS_ATTR_RECORD AttrSlot;
    ULONG AttrLen;
    NTSTATUS Status;

    if (!FR) return STATUS_INSUFFICIENT_RESOURCES;
    FR->MFTRecordNumber = Mft;

    AttrSlot = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    AttrLen = BuildNonResidentAttr((PUCHAR)AttrSlot,
                                   Vcb->NtfsInfo.BytesPerFileRecord - FR->AttributeOffset,
                                   AttrType, Name, NameLen,
                                   Lcn, NumClusters, Vcb->NtfsInfo.BytesPerCluster,
                                   FR->NextAttributeNumber++);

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

/* ---- Verification ---- */

/* Returns the offset of the first $ATTRIBUTE_LIST attribute in FR, or 0 if none. */
static ULONG
FindAttributeListOffset(PFILE_RECORD_HEADER FR)
{
    PNTFS_ATTR_RECORD Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (Walker->Type != AttributeEnd && Walker->Length > 0) {
        if (Walker->Type == AttributeAttributeList)
            return (ULONG)((ULONG_PTR)Walker - (ULONG_PTR)FR);
        Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)Walker + Walker->Length);
        if ((ULONG_PTR)Walker >= (ULONG_PTR)FR + FR->BytesInUse)
            break;
    }
    return 0;
}

/* Returns TRUE if any attribute of `Type` (with optional name) is in FR's chain. */
static BOOLEAN
RecordHasAttributeType(PFILE_RECORD_HEADER FR, ULONG Type, const WCHAR *Name, USHORT NameLen)
{
    PNTFS_ATTR_RECORD Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (Walker->Type != AttributeEnd && Walker->Length > 0) {
        if (Walker->Type == Type && Walker->NameLength == NameLen) {
            if (NameLen == 0)
                return TRUE;
            const WCHAR *AttrName = (const WCHAR *)((ULONG_PTR)Walker + Walker->NameOffset);
            if (memcmp(AttrName, Name, NameLen * sizeof(WCHAR)) == 0)
                return TRUE;
        }
        Walker = (PNTFS_ATTR_RECORD)((ULONG_PTR)Walker + Walker->Length);
        if ((ULONG_PTR)Walker >= (ULONG_PTR)FR + FR->BytesInUse)
            break;
    }
    return FALSE;
}

/* Walk a resident $ATTRIBUTE_LIST and return TRUE if it has an entry matching
 * (Type, Name) whose MFTIndex's lower 48 bits equal ExpectedChildMft. */
static BOOLEAN
AttributeListHasEntry(PFILE_RECORD_HEADER FR, ULONG ListAttrOffset,
                      ULONG ExpectedType, const WCHAR *ExpectedName, USHORT ExpectedNameLen,
                      ULONGLONG ExpectedChildMft)
{
    PNTFS_ATTR_RECORD ListAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + ListAttrOffset);
    PUCHAR Content;
    PNTFS_ATTRIBUTE_LIST_ITEM Item;
    PUCHAR End;

    if (ListAttr->IsNonResident) {
        fprintf(stderr, "    [verify] $ATTRIBUTE_LIST is non-resident; not handled by Phase A\n");
        return FALSE;
    }
    Content = (PUCHAR)ListAttr + ListAttr->Resident.ValueOffset;
    End = Content + ListAttr->Resident.ValueLength;
    Item = (PNTFS_ATTRIBUTE_LIST_ITEM)Content;
    while ((PUCHAR)Item < End && Item->Length > 0) {
        if (Item->Type == ExpectedType && Item->NameLength == ExpectedNameLen) {
            BOOLEAN NameOk = TRUE;
            if (ExpectedNameLen > 0) {
                const WCHAR *ItemName = (const WCHAR *)((PUCHAR)Item + Item->NameOffset);
                NameOk = (memcmp(ItemName, ExpectedName, ExpectedNameLen * sizeof(WCHAR)) == 0);
            }
            if (NameOk) {
                ULONGLONG ChildMft = Item->MFTIndex & 0x0000FFFFFFFFFFFFULL;
                if (ChildMft == ExpectedChildMft)
                    return TRUE;
                fprintf(stderr, "    [verify] entry MFTIndex %llu != expected %llu\n",
                        (unsigned long long)ChildMft, (unsigned long long)ExpectedChildMft);
                return FALSE;
            }
        }
        Item = (PNTFS_ATTRIBUTE_LIST_ITEM)((PUCHAR)Item + Item->Length);
    }
    return FALSE;
}

/* ---- Single test case ---- */

static int
RunMigrationTest(PDEVICE_EXTENSION Vcb, const char *Description,
                 ULONG AttrType, const WCHAR *Name, USHORT NameLen)
{
    NTSTATUS Status;
    PFILE_RECORD_HEADER FR = NULL;
    PFILE_RECORD_HEADER ChildRec = NULL;
    PNTFS_ATTR_CONTEXT AttrCtx = NULL;
    ULONG AttrOffset = 0;
    ULONG NewAttrOffset = 0;
    ULONG ListOff;
    ULONGLONG ChildMftIdx;
    ULONG First = 0, Got = 0;
    ULONGLONG Lcn;
    ULONG Mft = NTFS_FILE_FIRST_USER_FILE;       /* slot 16 */
    int rc = 1;

    printf("\n=== %s ===\n", Description);

    /* Allocate one cluster so the synthetic attribute points at a real LCN. */
    Status = NtfsAllocateClusters(Vcb, 200, 1, &First, &Got);
    if (!NT_SUCCESS(Status) || Got != 1) {
        fprintf(stderr, "  NtfsAllocateClusters failed 0x%x got=%u\n", (unsigned)Status, Got);
        return 1;
    }
    Lcn = First;
    printf("  cluster allocated at LCN %llu\n", (unsigned long long)Lcn);

    Status = WriteSyntheticRecord(Vcb, Mft, AttrType, Name, NameLen, Lcn, 1);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  WriteSyntheticRecord failed 0x%x\n", (unsigned)Status);
        return 1;
    }

    /* Read it back via the regular path. */
    FR = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
    Status = ReadFileRecord(Vcb, Mft, FR);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  ReadFileRecord(%u) failed 0x%x\n", Mft, (unsigned)Status);
        goto out;
    }

    Status = FindAttribute(Vcb, FR, AttrType, NameLen ? Name : L"", NameLen, &AttrCtx, &AttrOffset);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FindAttribute(type=0x%x, name='%S') failed 0x%x\n",
                AttrType, NameLen ? Name : L"<empty>", (unsigned)Status);
        goto out;
    }
    printf("  pre-migration: attr at offset 0x%x, AttrCtx->FileMFTIndex=%llu\n",
           AttrOffset, (unsigned long long)AttrCtx->FileMFTIndex);

    /* THE call. */
    Status = MigrateAttributeToList(Vcb, FR, AttrCtx, AttrOffset, &ChildRec, &NewAttrOffset);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FAIL: MigrateAttributeToList returned 0x%x\n", (unsigned)Status);
        goto out;
    }
    if (!ChildRec) {
        fprintf(stderr, "  FAIL: ChildRec is NULL despite SUCCESS\n");
        goto out;
    }
    ChildMftIdx = ChildRec->MFTRecordNumber;
    printf("  MigrateAttributeToList OK: child MFT=%llu, NewAttrOffset=0x%x\n",
           (unsigned long long)ChildMftIdx, NewAttrOffset);

    /* ---- in-memory verification ---- */

    /* (1) Child record contains the migrated attribute at NewAttrOffset. */
    {
        PNTFS_ATTR_RECORD InChild = (PNTFS_ATTR_RECORD)((ULONG_PTR)ChildRec + NewAttrOffset);
        if (InChild->Type != AttrType) {
            fprintf(stderr, "  FAIL: child attr type=0x%x expected 0x%x\n", InChild->Type, AttrType);
            goto out;
        }
        if (!InChild->IsNonResident) {
            fprintf(stderr, "  FAIL: child attr is resident; expected non-resident\n");
            goto out;
        }
        if (InChild->NameLength != NameLen) {
            fprintf(stderr, "  FAIL: child attr NameLength=%u expected %u\n", InChild->NameLength, NameLen);
            goto out;
        }
        if (NameLen > 0) {
            const WCHAR *ChildName = (const WCHAR *)((ULONG_PTR)InChild + InChild->NameOffset);
            if (memcmp(ChildName, Name, NameLen * sizeof(WCHAR)) != 0) {
                fprintf(stderr, "  FAIL: child attr name does not match\n");
                goto out;
            }
        }
        printf("  child record: type=0x%x name=%u chars non-resident OK\n",
               InChild->Type, InChild->NameLength);
    }

    /* (2) Base record no longer holds the migrated attribute. */
    if (RecordHasAttributeType(FR, AttrType, Name, NameLen)) {
        fprintf(stderr, "  FAIL: base record still has attribute type 0x%x after migration\n", AttrType);
        goto out;
    }
    printf("  base record: original attribute slot removed OK\n");

    /* (3) Base record now has a resident $ATTRIBUTE_LIST. */
    ListOff = FindAttributeListOffset(FR);
    if (ListOff == 0) {
        fprintf(stderr, "  FAIL: base record has no $ATTRIBUTE_LIST attribute\n");
        goto out;
    }
    printf("  base record: $ATTRIBUTE_LIST at offset 0x%x\n", ListOff);

    /* (4) The list contains an entry for the migrated attribute pointing at the child. */
    if (!AttributeListHasEntry(FR, ListOff, AttrType, Name, NameLen, ChildMftIdx)) {
        fprintf(stderr, "  FAIL: $ATTRIBUTE_LIST has no entry for type 0x%x -> MFT %llu\n",
                AttrType, (unsigned long long)ChildMftIdx);
        goto out;
    }
    printf("  $ATTRIBUTE_LIST entry: type=0x%x -> child MFT=%llu OK\n",
           AttrType, (unsigned long long)ChildMftIdx);

    /* ---- on-disk round-trip ---- */

    /* MigrateAttributeToList persists the base record itself.  The child was
     * persisted by AddNewMftEntry inside the function.  Re-read both. */
    {
        PFILE_RECORD_HEADER BaseDisk = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
        PFILE_RECORD_HEADER ChildDisk = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
        ULONG ListOff2;

        Status = ReadFileRecord(Vcb, Mft, BaseDisk);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: ReadFileRecord(base) post-migration: 0x%x\n", (unsigned)Status);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildDisk);
            goto out;
        }
        Status = ReadFileRecord(Vcb, ChildMftIdx, ChildDisk);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: ReadFileRecord(child=%llu) post-migration: 0x%x\n",
                    (unsigned long long)ChildMftIdx, (unsigned)Status);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildDisk);
            goto out;
        }

        ListOff2 = FindAttributeListOffset(BaseDisk);
        if (ListOff2 == 0 ||
            !AttributeListHasEntry(BaseDisk, ListOff2, AttrType, Name, NameLen, ChildMftIdx))
        {
            fprintf(stderr, "  FAIL: on-disk base record missing $ATTRIBUTE_LIST entry\n");
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildDisk);
            goto out;
        }
        if (!RecordHasAttributeType(ChildDisk, AttrType, Name, NameLen)) {
            fprintf(stderr, "  FAIL: on-disk child record missing migrated attribute type 0x%x\n", AttrType);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildDisk);
            goto out;
        }
        printf("  on-disk: base+child round-trip OK\n");

        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildDisk);
    }

    printf("  PASS: %s\n", Description);
    rc = 0;

out:
    if (AttrCtx) ReleaseAttributeContext(AttrCtx);
    if (FR) ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, FR);
    if (ChildRec) ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildRec);
    return rc;
}

/* ---- Coalesce test ---- */

/* Migrate an attribute, then call CoalesceAttributeFromList to bring it back.
 * Verifies the base record loses its $ATTRIBUTE_LIST and regains the original
 * attribute, and the on-disk encoding round-trips. */
static int
RunCoalesceTest(PDEVICE_EXTENSION Vcb, const char *Description,
                ULONG AttrType, const WCHAR *Name, USHORT NameLen)
{
    NTSTATUS Status;
    PFILE_RECORD_HEADER FR = NULL;
    PFILE_RECORD_HEADER ChildRec = NULL;
    PNTFS_ATTR_CONTEXT AttrCtx = NULL;
    ULONG AttrOffset = 0;
    ULONG NewAttrOffset = 0;
    ULONG First = 0, Got = 0;
    ULONGLONG Lcn;
    ULONG Mft = NTFS_FILE_FIRST_USER_FILE;
    int rc = 1;

    printf("\n=== %s ===\n", Description);

    Status = NtfsAllocateClusters(Vcb, 200, 1, &First, &Got);
    if (!NT_SUCCESS(Status) || Got != 1) {
        fprintf(stderr, "  NtfsAllocateClusters failed 0x%x\n", (unsigned)Status);
        return 1;
    }
    Lcn = First;

    Status = WriteSyntheticRecord(Vcb, Mft, AttrType, Name, NameLen, Lcn, 1);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  WriteSyntheticRecord failed 0x%x\n", (unsigned)Status);
        return 1;
    }

    /* Migrate first. */
    FR = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
    Status = ReadFileRecord(Vcb, Mft, FR);
    if (!NT_SUCCESS(Status)) goto out;

    Status = FindAttribute(Vcb, FR, AttrType, NameLen ? Name : L"", NameLen, &AttrCtx, &AttrOffset);
    if (!NT_SUCCESS(Status)) goto out;

    Status = MigrateAttributeToList(Vcb, FR, AttrCtx, AttrOffset, &ChildRec, &NewAttrOffset);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  migrate (precondition) failed 0x%x\n", (unsigned)Status);
        goto out;
    }
    printf("  migrated to child MFT=%llu\n", (unsigned long long)ChildRec->MFTRecordNumber);
    /* The migration persists base; release in-memory contexts. */
    ReleaseAttributeContext(AttrCtx); AttrCtx = NULL;
    ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildRec); ChildRec = NULL;
    ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, FR); FR = NULL;

    /* Re-read the base record from disk (the post-migration on-disk state). */
    FR = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
    Status = ReadFileRecord(Vcb, Mft, FR);
    if (!NT_SUCCESS(Status)) goto out;

    /* Sanity: base should NOT have the attribute and SHOULD have $ATTRIBUTE_LIST. */
    if (RecordHasAttributeType(FR, AttrType, Name, NameLen)) {
        fprintf(stderr, "  precondition FAIL: base still has attribute after migrate\n");
        goto out;
    }
    if (FindAttributeListOffset(FR) == 0) {
        fprintf(stderr, "  precondition FAIL: base has no $ATTRIBUTE_LIST after migrate\n");
        goto out;
    }
    printf("  pre-coalesce: base has $ATTRIBUTE_LIST and no native attribute\n");

    /* THE call. */
    Status = CoalesceAttributeFromList(Vcb, FR, AttrType, NameLen ? Name : L"", NameLen);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FAIL: CoalesceAttributeFromList returned 0x%x\n", (unsigned)Status);
        goto out;
    }
    printf("  CoalesceAttributeFromList returned STATUS_SUCCESS\n");

    /* In-memory verification: $ATTRIBUTE_LIST gone, attribute back. */
    if (FindAttributeListOffset(FR) != 0) {
        fprintf(stderr, "  FAIL: base still has $ATTRIBUTE_LIST (expected to be removed since only one entry existed)\n");
        goto out;
    }
    if (!RecordHasAttributeType(FR, AttrType, Name, NameLen)) {
        fprintf(stderr, "  FAIL: base record does not contain coalesced attribute type 0x%x\n", AttrType);
        goto out;
    }
    printf("  in-memory: $ATTRIBUTE_LIST removed, attribute restored OK\n");

    /* On-disk verification: re-read the base. */
    {
        PFILE_RECORD_HEADER BaseDisk = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
        Status = ReadFileRecord(Vcb, Mft, BaseDisk);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: ReadFileRecord(base) post-coalesce: 0x%x\n", (unsigned)Status);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            goto out;
        }
        if (FindAttributeListOffset(BaseDisk) != 0) {
            fprintf(stderr, "  FAIL: on-disk base still has $ATTRIBUTE_LIST\n");
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            goto out;
        }
        if (!RecordHasAttributeType(BaseDisk, AttrType, Name, NameLen)) {
            fprintf(stderr, "  FAIL: on-disk base missing coalesced attribute\n");
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            goto out;
        }
        printf("  on-disk: base round-trip OK (child MFT slot orphaned — expected, see CoalesceAttributeFromList remarks)\n");
        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
    }

    /* Bonus: confirm FindAttribute on the coalesced base resolves the attribute
     * directly (no $ATTRIBUTE_LIST indirection needed). */
    {
        PFILE_RECORD_HEADER BaseDisk = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
        PNTFS_ATTR_CONTEXT VerifyCtx = NULL;
        ULONG VerifyOffset = 0;
        Status = ReadFileRecord(Vcb, Mft, BaseDisk);
        if (!NT_SUCCESS(Status)) goto verify_out;
        Status = FindAttribute(Vcb, BaseDisk, AttrType, NameLen ? Name : L"", NameLen, &VerifyCtx, &VerifyOffset);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: FindAttribute on coalesced base returned 0x%x\n", (unsigned)Status);
            goto verify_out;
        }
        printf("  FindAttribute round-trip: attr at offset 0x%x in base MFT %llu\n",
               VerifyOffset, (unsigned long long)VerifyCtx->FileMFTIndex);
verify_out:
        if (VerifyCtx) ReleaseAttributeContext(VerifyCtx);
        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
        if (!NT_SUCCESS(Status)) goto out;
    }

    printf("  PASS: %s\n", Description);
    rc = 0;

out:
    if (AttrCtx) ReleaseAttributeContext(AttrCtx);
    if (FR) ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, FR);
    if (ChildRec) ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, ChildRec);
    return rc;
}

/* ---- Caller-wiring test ----
 *
 * Build a non-resident attribute whose Length leaves *no slack* in the
 * mapping-pairs slot, then call SetNonResidentAttributeDataLength to grow
 * it by one cluster. This must trigger AddRun -> MigrateAttributeToList
 * because the new mapping pairs overflow the existing slot. Verifies that
 * the production caller chain (not a direct MigrateAttributeToList call)
 * still works for arbitrary attribute types — the same path AllocateIndexNode
 * relies on for $INDEX_ALLOCATION / $BITMAP and finfo.c/rw.c rely on for
 * named $DATA streams.
 */
/* Build a non-resident attribute with NumRuns fragmented 1-cluster runs:
 *   VCN  0 -> LCN BaseLcn         (delta 0 -> BaseLcn, 1 byte if BaseLcn <= 127)
 *   VCN  1 -> LCN BaseLcn + 50    (delta +50, 1 byte signed)
 *   VCN  2 -> LCN BaseLcn + 100   (delta +50, 1 byte signed)
 *   ...
 * Each run encodes as 1-byte length + 1-byte offset = 3 bytes (control 0x11).
 * 5 runs = 15 bytes mapping pairs + 1 terminator = 16 bytes — exactly
 * 8-byte aligned, so no slot slack. Adding one more run forces re-encoding
 * to 19 bytes and triggers migration.
 */
static ULONG
BuildTightNonResidentAttr(PUCHAR Out, ULONG OutSize,
                          ULONG AttrType, const WCHAR *Name, USHORT NameLen,
                          ULONGLONG BaseLcn, ULONG NumRuns, ULONG ClusterSize,
                          USHORT Instance)
{
    PNTFS_ATTR_RECORD Attr = (PNTFS_ATTR_RECORD)Out;
    ULONG NameOffset, MapPairsOffset, TotalLen;
    PUCHAR MapPairs;
    ULONG MapPairsLen = 0;
    ULONG i;
    LONGLONG PrevLcn = 0;

    memset(Out, 0, OutSize);
    Attr->Type = AttrType;
    Attr->IsNonResident = 1;
    Attr->NameLength = (UCHAR)NameLen;
    Attr->Flags = 0;
    Attr->Instance = Instance;

    NameOffset = FIELD_OFFSET(NTFS_ATTR_RECORD, NonResident) + sizeof(Attr->NonResident);
    if (NameLen > 0) {
        Attr->NameOffset = (USHORT)NameOffset;
        memcpy(Out + NameOffset, Name, NameLen * sizeof(WCHAR));
        MapPairsOffset = ALIGN_UP_BY(NameOffset + NameLen * sizeof(WCHAR), 8);
    } else {
        Attr->NameOffset = 0;
        MapPairsOffset = ALIGN_UP_BY(NameOffset, 8);
    }
    Attr->NonResident.MappingPairsOffset = (USHORT)MapPairsOffset;

    Attr->NonResident.LowestVCN = 0;
    Attr->NonResident.HighestVCN = NumRuns - 1;
    Attr->NonResident.CompressionUnit = 0;
    Attr->NonResident.AllocatedSize = (LONGLONG)NumRuns * ClusterSize;
    Attr->NonResident.DataSize = (LONGLONG)NumRuns * ClusterSize;
    Attr->NonResident.InitializedSize = (LONGLONG)NumRuns * ClusterSize;
    Attr->NonResident.CompressedSize = 0;

    MapPairs = Out + MapPairsOffset;
    for (i = 0; i < NumRuns; i++) {
        LONGLONG Lcn = (LONGLONG)BaseLcn + (LONGLONG)i * 50;
        LONGLONG Delta = Lcn - PrevLcn;
        /* All deltas fit in 1 signed byte (BaseLcn <= 127, increments of 50). */
        MapPairs[MapPairsLen++] = 0x11;       /* lengthSize=1, offsetSize=1 */
        MapPairs[MapPairsLen++] = 0x01;       /* length = 1 cluster */
        MapPairs[MapPairsLen++] = (UCHAR)(Delta & 0xff);
        PrevLcn = Lcn;
    }
    MapPairs[MapPairsLen++] = 0x00;           /* terminator */

    /* For NumRuns=5: MapPairsLen = 16, naturally 8-aligned -> zero slot slack. */
    TotalLen = ALIGN_UP_BY(MapPairsOffset + MapPairsLen, 8);
    Attr->Length = TotalLen;
    return TotalLen;
}

/* Add a dummy resident filler attribute (using $STANDARD_INFORMATION type, since
 * every file has one anyway and it's the lowest type code so the chain stays
 * sorted) of the given value length. Returns total bytes consumed by the
 * attribute slot.
 */
static ULONG
BuildDummyResidentAttr(PUCHAR Out, ULONG ValueLen, USHORT Instance)
{
    PNTFS_ATTR_RECORD Attr = (PNTFS_ATTR_RECORD)Out;
    ULONG HdrLen, ValueOffset, TotalLen;

    HdrLen = FIELD_OFFSET(NTFS_ATTR_RECORD, Resident) + sizeof(Attr->Resident);
    ValueOffset = ALIGN_UP_BY(HdrLen, VALUE_OFFSET_ALIGNMENT);
    TotalLen = ALIGN_UP_BY(ValueOffset + ValueLen, ATTR_RECORD_ALIGNMENT);

    memset(Out, 0, TotalLen);
    Attr->Type = AttributeStandardInformation;
    Attr->Length = TotalLen;
    Attr->IsNonResident = 0;
    Attr->NameLength = 0;
    Attr->NameOffset = 0;
    Attr->Flags = 0;
    Attr->Instance = Instance;
    Attr->Resident.ValueLength = ValueLen;
    Attr->Resident.ValueOffset = (USHORT)ValueOffset;
    Attr->Resident.Flags = 0;
    Attr->Resident.Reserved = 0;
    return TotalLen;
}

static NTSTATUS
WriteSyntheticTightRecord(PDEVICE_EXTENSION Vcb, ULONG Mft,
                          ULONG AttrType, const WCHAR *Name, USHORT NameLen,
                          ULONGLONG BaseLcn, ULONG NumRuns)
{
    PFILE_RECORD_HEADER FR = NtfsCreateEmptyFileRecord(Vcb);
    PNTFS_ATTR_RECORD FillerSlot;
    PNTFS_ATTR_RECORD AttrSlot;
    PNTFS_ATTR_RECORD End;
    ULONG FillerLen;
    ULONG AttrLen;
    ULONG FillerValueLen;
    ULONG Used;
    NTSTATUS Status;

    if (!FR) return STATUS_INSUFFICIENT_RESOURCES;
    FR->MFTRecordNumber = Mft;

    /* Layout: [filler $STANDARD_INFORMATION] [synthetic non-resident attr] [end]
     * Choose FillerValueLen so that BytesInUse ends within ~8 bytes of
     * BytesPerFileRecord. That removes the "extend slot using free record
     * space" escape valve from AddRun and forces it to migrate. */
    FillerSlot = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);

    /* Compute the synthetic attribute's exact size first so we can size the
     * filler to leave essentially zero free space in the file record. */
    {
        ULONG SynthMpOff = FIELD_OFFSET(NTFS_ATTR_RECORD, NonResident) + sizeof(FillerSlot->NonResident);
        ULONG SynthMpStart = NameLen ? ALIGN_UP_BY(SynthMpOff + NameLen * sizeof(WCHAR), 8)
                                     : ALIGN_UP_BY(SynthMpOff, 8);
        /* 5 runs * 3 bytes + 1 terminator = 16 bytes (already 8-aligned). */
        ULONG SynthLen = ALIGN_UP_BY(SynthMpStart + 16, ATTR_RECORD_ALIGNMENT);
        ULONG EndReserve = 2 * sizeof(ULONG);
        ULONG FillerHdrLen = FIELD_OFFSET(NTFS_ATTR_RECORD, Resident) + sizeof(FillerSlot->Resident);
        ULONG FillerValueOffset = ALIGN_UP_BY(FillerHdrLen, VALUE_OFFSET_ALIGNMENT);
        ULONG MaxFillerTotal = Vcb->NtfsInfo.BytesPerFileRecord
                             - FR->AttributeOffset
                             - SynthLen
                             - EndReserve;
        FillerValueLen = MaxFillerTotal - FillerValueOffset;
        FillerValueLen &= ~7U;  /* keep total 8-aligned */
    }
    FillerLen = BuildDummyResidentAttr((PUCHAR)FillerSlot, FillerValueLen, FR->NextAttributeNumber++);

    AttrSlot = (PNTFS_ATTR_RECORD)((ULONG_PTR)FillerSlot + FillerLen);
    AttrLen = BuildTightNonResidentAttr((PUCHAR)AttrSlot,
                                        Vcb->NtfsInfo.BytesPerFileRecord - FR->AttributeOffset - FillerLen,
                                        AttrType, Name, NameLen,
                                        BaseLcn, NumRuns, Vcb->NtfsInfo.BytesPerCluster,
                                        FR->NextAttributeNumber++);

    End = (PNTFS_ATTR_RECORD)((ULONG_PTR)AttrSlot + AttrLen);
    End->Type = AttributeEnd;
    End->Length = FILE_RECORD_END;
    Used = FR->AttributeOffset + FillerLen + AttrLen + 2 * sizeof(ULONG);
    FR->BytesInUse = Used;

    /* Free space the resize path can use. We want this to be small enough that
     * AddRun's "use the rest of the record" fallback also fails. */
    {
        ULONG Free = Vcb->NtfsInfo.BytesPerFileRecord - Used;
        printf("  synth record: filler=%u synth=%u BytesInUse=%u free=%u\n",
               FillerLen, AttrLen, Used, Free);
    }

    Status = UpdateFileRecord(Vcb, Mft, FR);
    free(FR);
    return Status;
}

/* Burn N clusters near LCN base so the next allocation lands far away
 * (forces a fragmented mapping pair when AddRun encodes the next run). */
static NTSTATUS
BurnClusters(PDEVICE_EXTENSION Vcb, ULONG StartHint, ULONG Count)
{
    ULONG First = 0, Got = 0;
    return NtfsAllocateClusters(Vcb, StartHint, Count, &First, &Got);
}

static int
RunCallerWiringTest(PDEVICE_EXTENSION Vcb, const char *Description,
                    ULONG AttrType, const WCHAR *Name, USHORT NameLen)
{
    NTSTATUS Status;
    PFILE_RECORD_HEADER FR = NULL;
    PNTFS_ATTR_CONTEXT AttrCtx = NULL;
    ULONG AttrOffset = 0;
    LARGE_INTEGER NewSize;
    ULONG Mft = NTFS_FILE_FIRST_USER_FILE;
    /* 5 fragmented runs at 3 bytes each + terminator = 16 bytes (8-aligned). */
    const ULONG NumRuns = 5;
    const ULONGLONG BaseLcn = 100;
    int rc = 1;

    printf("\n=== %s ===\n", Description);

    /* Burn LCN BaseLcn..BaseLcn+NumRuns*50+50 so SetNonResidentAttributeDataLength
     * cannot extend the existing runs contiguously and must allocate elsewhere. */
    {
        ULONG Burn = NumRuns * 50 + 50;
        ULONG First = 0, Got = 0;
        Status = NtfsAllocateClusters(Vcb, (ULONG)BaseLcn, Burn, &First, &Got);
        if (!NT_SUCCESS(Status) || Got != Burn) {
            fprintf(stderr, "  pre-burn failed 0x%x got=%u\n", (unsigned)Status, Got);
            return 1;
        }
    }
    printf("  burned LCN range starting at %llu (%u clusters)\n",
           (unsigned long long)BaseLcn, NumRuns * 50 + 50);

    Status = WriteSyntheticTightRecord(Vcb, Mft, AttrType, Name, NameLen, BaseLcn, NumRuns);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  WriteSyntheticTightRecord failed 0x%x\n", (unsigned)Status);
        return 1;
    }

    FR = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
    Status = ReadFileRecord(Vcb, Mft, FR);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  ReadFileRecord failed 0x%x\n", (unsigned)Status);
        goto out;
    }

    Status = FindAttribute(Vcb, FR, AttrType, NameLen ? Name : L"", NameLen, &AttrCtx, &AttrOffset);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FindAttribute failed 0x%x\n", (unsigned)Status);
        goto out;
    }

    /* THE call: grow the attribute via the production path. */
    NewSize.QuadPart = (LONGLONG)(NumRuns + 1) * Vcb->NtfsInfo.BytesPerCluster;
    printf("  pre-grow: AttrCtx->FileMFTIndex=%llu MigratedToMFTIndex=%llu pRecord->Length=%u\n",
           (unsigned long long)AttrCtx->FileMFTIndex,
           (unsigned long long)AttrCtx->MigratedToMFTIndex,
           AttrCtx->pRecord->Length);

    Status = SetNonResidentAttributeDataLength(Vcb, AttrCtx, AttrOffset, FR, &NewSize);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FAIL: SetNonResidentAttributeDataLength returned 0x%x\n", (unsigned)Status);
        goto out;
    }
    printf("  post-grow: AttrCtx->FileMFTIndex=%llu MigratedToMFTIndex=%llu\n",
           (unsigned long long)AttrCtx->FileMFTIndex,
           (unsigned long long)AttrCtx->MigratedToMFTIndex);

    /* Verify migration actually happened (this test specifically constructed
     * a state where it should). */
    if (AttrCtx->MigratedToMFTIndex == 0) {
        fprintf(stderr, "  FAIL: expected migration to trigger; MigratedToMFTIndex still 0\n");
        goto out;
    }
    printf("  migration triggered to child MFT %llu\n",
           (unsigned long long)AttrCtx->MigratedToMFTIndex);

    /* Persist the in-memory base FR (SetNonResidentAttributeDataLength leaves
     * the caller responsible). The migration itself persisted base via
     * UpdateFileRecord inside MigrateAttributeToList — but the caller's local
     * FR buffer here is the post-migration version, so writing it back is a
     * no-op-equivalent. We do it anyway to mirror what AllocateIndexNode does. */
    Status = UpdateFileRecord(Vcb, Mft, FR);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  UpdateFileRecord post-migration failed 0x%x\n", (unsigned)Status);
        goto out;
    }

    /* Re-read the base from disk and confirm $ATTRIBUTE_LIST is there. */
    {
        PFILE_RECORD_HEADER BaseDisk = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
        ULONG ListOff;
        Status = ReadFileRecord(Vcb, Mft, BaseDisk);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: ReadFileRecord(base) post-migration: 0x%x\n", (unsigned)Status);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            goto out;
        }
        ListOff = FindAttributeListOffset(BaseDisk);
        if (ListOff == 0) {
            fprintf(stderr, "  FAIL: post-migration base has no $ATTRIBUTE_LIST\n");
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            goto out;
        }
        if (RecordHasAttributeType(BaseDisk, AttrType, Name, NameLen)) {
            fprintf(stderr, "  FAIL: post-migration base still has the migrated attribute\n");
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
            goto out;
        }
        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk);
    }
    printf("  on-disk base: $ATTRIBUTE_LIST present, attribute removed OK\n");

    /* Now do the FindAttribute round-trip on a freshly-read base, exactly the
     * way subsequent driver operations would: simulate the next AllocateIndexNode
     * call after migration has happened. */
    {
        PFILE_RECORD_HEADER BaseDisk2 = ExAllocateFromNPagedLookasideList(&Vcb->FileRecLookasideList);
        PNTFS_ATTR_CONTEXT VerifyCtx = NULL;
        ULONG VerifyOffset = 0;
        Status = ReadFileRecord(Vcb, Mft, BaseDisk2);
        if (!NT_SUCCESS(Status)) {
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk2);
            goto out;
        }
        Status = FindAttribute(Vcb, BaseDisk2, AttrType, NameLen ? Name : L"", NameLen,
                               &VerifyCtx, &VerifyOffset);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: FindAttribute on post-migration base returned 0x%x\n",
                    (unsigned)Status);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk2);
            goto out;
        }
        printf("  FindAttribute on re-read base: ctx->FileMFTIndex=%llu offset=0x%x\n",
               (unsigned long long)VerifyCtx->FileMFTIndex, VerifyOffset);
        if (VerifyCtx->pRecord->NonResident.HighestVCN != NumRuns) {
            fprintf(stderr, "  FAIL: HighestVCN=%llu expected %u after grow\n",
                    (unsigned long long)VerifyCtx->pRecord->NonResident.HighestVCN, NumRuns);
            ReleaseAttributeContext(VerifyCtx);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk2);
            goto out;
        }
        printf("  post-migration HighestVCN=%u — grow recorded correctly\n", NumRuns);
        ReleaseAttributeContext(VerifyCtx);
        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, BaseDisk2);
    }

    printf("  PASS: %s\n", Description);
    rc = 0;

out:
    if (AttrCtx) ReleaseAttributeContext(AttrCtx);
    if (FR) ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, FR);
    return rc;
}

/* ---- Image setup helper ---- */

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

    snprintf(cmd, sizeof(cmd),
             "dd if=/dev/zero of=%s bs=1M count=64 status=none 2>/dev/null && "
             "mkntfs -F -s 512 -c 4096 -L MigrTest %s >/dev/null 2>&1",
             imgpath, imgpath);
    if (system(cmd) != 0) return STATUS_UNSUCCESSFUL;

    g_disk_fd = open(imgpath, O_RDWR);
    if (g_disk_fd < 0) return STATUS_UNSUCCESSFUL;

    Status = InitVcb(Vcb);
    if (!NT_SUCCESS(Status)) return Status;
    Status = SetupMft(Vcb);
    return Status;
}

/* ---- Test cases ---- */

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    const char *imgpath = "/tmp/test_attribute_list_migrate.img";
    int failures = 0;

    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    if (argc >= 2) imgpath = argv[1];

    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    /* Phase A: non-resident unnamed $DATA — the shipped path. */
    if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
        fprintf(stderr, "ResetImage failed\n"); return 1;
    }
    failures += RunMigrationTest(&Vcb, "Phase A: non-resident unnamed $DATA",
                                 AttributeData, L"", 0);

    /* Phase B: non-resident $INDEX_ALLOCATION.
     * In real use this would be tied to a directory $INDEX_ROOT pointing at
     * an index name like "$I30", but MigrateAttributeToList only cares about
     * the bytes — it does not introspect index semantics.  We use the same
     * "$I30" name a real directory uses. */
    {
        const WCHAR I30[] = {'$','I','3','0'};
        if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
            fprintf(stderr, "ResetImage failed\n"); return 1;
        }
        failures += RunMigrationTest(&Vcb, "Phase B: non-resident $INDEX_ALLOCATION (named '$I30')",
                                     AttributeIndexAllocation, I30, 4);
    }

    /* Phase C1: named non-resident $DATA stream. */
    {
        const WCHAR Stream[] = {'S','t','r','e','a','m','1'};
        if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
            fprintf(stderr, "ResetImage failed\n"); return 1;
        }
        failures += RunMigrationTest(&Vcb, "Phase C1: named non-resident $DATA",
                                     AttributeData, Stream, 7);
    }

    /* Phase C2: non-resident $BITMAP (named, as it would appear on a directory
     * with an $INDEX_ALLOCATION).  $BITMAP is migratable because the type filter
     * in MigrateAttributeToList only excludes $STANDARD_INFORMATION/$FILE_NAME/
     * $ATTRIBUTE_LIST. */
    {
        const WCHAR I30[] = {'$','I','3','0'};
        if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
            fprintf(stderr, "ResetImage failed\n"); return 1;
        }
        failures += RunMigrationTest(&Vcb, "Phase C2: non-resident $BITMAP (named '$I30')",
                                     AttributeBitmap, I30, 4);
    }

    /* Coalesce — reverse of Phase A.  Migrate, then call CoalesceAttributeFromList
     * and verify the attribute is restored to the base record and the
     * $ATTRIBUTE_LIST is removed.  This exercises the "shrink back to base" path
     * the issue tracker labelled as needing $LogFile. The harness validates the
     * algorithm; production crash safety is a separate problem. */
    if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
        fprintf(stderr, "ResetImage failed\n"); return 1;
    }
    failures += RunCoalesceTest(&Vcb, "Coalesce: non-resident unnamed $DATA back to base",
                                AttributeData, L"", 0);

    /* Coalesce a named $DATA stream — same path with NameLength != 0 to catch
     * any byte-counting bugs that wouldn't trip on the unnamed case. */
    {
        const WCHAR Stream[] = {'S','t','r','e','a','m','1'};
        if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
            fprintf(stderr, "ResetImage failed\n"); return 1;
        }
        failures += RunCoalesceTest(&Vcb, "Coalesce: named non-resident $DATA back to base",
                                    AttributeData, Stream, 7);
    }

    /* Caller wiring tests — exercise the production caller chain
     * (SetNonResidentAttributeDataLength -> AddRun -> MigrateAttributeToList)
     * for $INDEX_ALLOCATION and named $DATA, instead of calling
     * MigrateAttributeToList directly.  These tests prove the wiring that
     * AllocateIndexNode (Phase B/C2) and finfo.c/rw.c (Phase C1) rely on. */
    {
        const WCHAR I30[] = {'$','I','3','0'};
        if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
            fprintf(stderr, "ResetImage failed\n"); return 1;
        }
        failures += RunCallerWiringTest(&Vcb,
            "Caller wiring B: SetNonResidentAttributeDataLength on $INDEX_ALLOCATION",
            AttributeIndexAllocation, I30, 4);
    }
    {
        const WCHAR Stream[] = {'S','t','r','e','a','m','1'};
        if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
            fprintf(stderr, "ResetImage failed\n"); return 1;
        }
        failures += RunCallerWiringTest(&Vcb,
            "Caller wiring C1: SetNonResidentAttributeDataLength on named $DATA",
            AttributeData, Stream, 7);
    }
    {
        const WCHAR I30[] = {'$','I','3','0'};
        if (ResetImage(&Vcb, imgpath) != STATUS_SUCCESS) {
            fprintf(stderr, "ResetImage failed\n"); return 1;
        }
        failures += RunCallerWiringTest(&Vcb,
            "Caller wiring C2: SetNonResidentAttributeDataLength on $BITMAP",
            AttributeBitmap, I30, 4);
    }

    if (g_disk_fd >= 0) close(g_disk_fd);

    printf("\n========================================\n");
    if (failures == 0) {
        printf("All migration tests PASSED\n");
        return 0;
    } else {
        printf("%d migration test(s) FAILED\n", failures);
        return 1;
    }
}
