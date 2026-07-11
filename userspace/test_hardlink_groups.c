/*
 * Hardlink lifecycle regression (the C:\msys64\tmp\hlt scenario, driver-built).
 *
 * Builds - through the driver's own create path (NtfsLinkFileRecord, i.e. the
 * FileLinkInformation flow) - the exact state that was undeletable on-target:
 * two hard-link groups in ONE directory, with enough links that the base MFT
 * records overflow into $ATTRIBUTE_LIST child records and the directory's
 * $I30 index splits into INDX sub-nodes:
 *
 *   group A: target 't'    + links l1..l23              (8.3-valid names)
 *   group B: target 'tgt2' + LongNameAliasNumber1..22   (long names, case-insensitive)
 *   group C: target 'tc'   + PosixCaseName1..10         (POSIX namespace, case-sensitive)
 *
 * Assertions:
 *   - after EVERY create: on-disk LinkCount == number of non-DOS names, and a
 *     full name walk (base record + attribute-list children) agrees;
 *   - record-shape invariant: AttributeEnd marker sits at BytesInUse-8 and
 *     BytesInUse <= BytesPerFileRecord even at maximum fill;
 *   - every name is then deleted through the exact cleanup.c call shape
 *     (NtfsDeleteFileRecord with LinkName=NULL, LinkParentMftIndex=0,
 *     CaseSensitive=FALSE) - every delete must succeed;
 *   - after EVERY delete: LinkCount decremented (record freed after the last);
 *   - all names unresolvable afterwards; all records released.
 *
 * The resulting image is left at /tmp/test_hardlink_groups.img for external
 * validation (harness chkdsk / ntfs-3g).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs.h"

/* ---- Stubs (same shape as test_attrlist_nonresident.c) ---- */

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

#ifndef STATUS_DISK_FULL
#define STATUS_DISK_FULL ((NTSTATUS)0xC000007FL)
#endif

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

/* ---- helpers ---- */

static void AsciiToW(WCHAR *dst, const char *src)
{
    while (*src) *dst++ = (WCHAR)*src++;
    *dst = 0;
}

static void MakeUString(UNICODE_STRING *u, WCHAR *buf, const char *ascii)
{
    AsciiToW(buf, ascii);
    u->Buffer = buf;
    u->Length = (USHORT)(_ntfs_wcslen(buf) * sizeof(WCHAR));
    u->MaximumLength = u->Length;
}

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* Count non-DOS $FILE_NAMEs across the base record and its attribute-list
 * children; also validate the AttributeEnd/BytesInUse record-shape invariant
 * on every record touched. */
static ULONG
CountNames(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex, const char *tag)
{
    PFILE_RECORD_HEADER FR = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_RECORD Attr;
    ULONG Count = 0;
    ULONGLONG Children[64];
    ULONG NChildren = 0, ci;

    if (!NT_SUCCESS(ReadFileRecord(Vcb, MftIndex, FR))) { free(FR); return 0; }

    /* record-shape invariant: walking the chain must land the END marker at
     * BytesInUse-8, and BytesInUse must fit the record. */
    CHECK(FR->BytesInUse <= Vcb->NtfsInfo.BytesPerFileRecord,
          "%s: BytesInUse %u > record size", tag, FR->BytesInUse);
    Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (Attr->Type != AttributeEnd && Attr->Length > 0 &&
           (ULONG_PTR)Attr < (ULONG_PTR)FR + FR->BytesInUse)
    {
        if (Attr->Type == AttributeFileName && !Attr->IsNonResident) {
            PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)((ULONG_PTR)Attr + Attr->Resident.ValueOffset);
            if (Fn->NameType != NTFS_FILE_NAME_DOS)
                Count++;
        }
        if (Attr->Type == AttributeAttributeList) {
            /* resident or non-resident: use the driver's own reader */
            PUCHAR Value = NULL;
            ULONG ValueLen = 0;
            if (NT_SUCCESS(NtfsReadAttributeListValue(Vcb, Attr, &Value, &ValueLen))) {
                PUCHAR P = Value, E = Value + ValueLen;
                while (P + 0x1A <= E) {
                    PNTFS_ATTRIBUTE_LIST_ITEM It = (PNTFS_ATTRIBUTE_LIST_ITEM)P;
                    if (It->Length == 0) break;
                    if (It->Type == AttributeFileName &&
                        (It->MFTIndex & NTFS_MFT_MASK) != MftIndex &&
                        NChildren < 64)
                        Children[NChildren++] = It->MFTIndex & NTFS_MFT_MASK;
                    P += It->Length;
                }
                ExFreePoolWithTag(Value, TAG_NTFS);
            }
        }
        Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)Attr + Attr->Length);
    }
    CHECK(Attr->Type == AttributeEnd, "%s: attribute walk did not end at AttributeEnd", tag);
    CHECK((ULONG_PTR)Attr - (ULONG_PTR)FR + 2 * sizeof(ULONG) == FR->BytesInUse,
          "%s: END marker at %u but BytesInUse=%u", tag,
          (ULONG)((ULONG_PTR)Attr - (ULONG_PTR)FR), FR->BytesInUse);

    for (ci = 0; ci < NChildren; ci++) {
        PFILE_RECORD_HEADER CR = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
        if (!NT_SUCCESS(ReadFileRecord(Vcb, Children[ci], CR))) { free(CR); continue; }
        Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)CR + CR->AttributeOffset);
        while (Attr->Type != AttributeEnd && Attr->Length > 0 &&
               (ULONG_PTR)Attr < (ULONG_PTR)CR + CR->BytesInUse)
        {
            if (Attr->Type == AttributeFileName && !Attr->IsNonResident) {
                PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)((ULONG_PTR)Attr + Attr->Resident.ValueOffset);
                if (Fn->NameType != NTFS_FILE_NAME_DOS)
                    Count++;
            }
            Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)Attr + Attr->Length);
        }
        free(CR);
    }

    free(FR);
    return Count;
}

/* Debug: print every $FILE_NAME of a record (base + children) with location. */
static void
DumpGroupState(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex, const char *tag)
{
    PFILE_RECORD_HEADER FR = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_RECORD Attr;
    ULONGLONG Children[64];
    ULONG NChildren = 0, ci;

    if (!NT_SUCCESS(ReadFileRecord(Vcb, MftIndex, FR))) { free(FR); return; }
    printf("  [%s] rec %llu LinkCount=%u biu=%u:", tag,
           (unsigned long long)MftIndex, FR->LinkCount, FR->BytesInUse);
    Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (Attr->Type != AttributeEnd && Attr->Length > 0 &&
           (ULONG_PTR)Attr < (ULONG_PTR)FR + FR->BytesInUse)
    {
        if (Attr->Type == AttributeFileName && !Attr->IsNonResident) {
            PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)((ULONG_PTR)Attr + Attr->Resident.ValueOffset);
            int k; char nm[64];
            for (k = 0; k < Fn->NameLength && k < 63; k++) nm[k] = (char)Fn->Name[k];
            nm[k] = 0;
            printf(" base:%s(ns%u,i%u)", nm, Fn->NameType, Attr->Instance);
        }
        if (Attr->Type == AttributeAttributeList) {
            PUCHAR Value = NULL; ULONG ValueLen = 0;
            if (NT_SUCCESS(NtfsReadAttributeListValue(Vcb, Attr, &Value, &ValueLen))) {
                PUCHAR P = Value, E = Value + ValueLen;
                while (P + 0x1A <= E) {
                    PNTFS_ATTRIBUTE_LIST_ITEM It = (PNTFS_ATTRIBUTE_LIST_ITEM)P;
                    if (It->Length == 0) break;
                    if (It->Type == AttributeFileName &&
                        (It->MFTIndex & NTFS_MFT_MASK) != MftIndex && NChildren < 64)
                        Children[NChildren++] = It->MFTIndex & NTFS_MFT_MASK;
                    P += It->Length;
                }
                ExFreePoolWithTag(Value, TAG_NTFS);
            }
        }
        Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)Attr + Attr->Length);
    }
    for (ci = 0; ci < NChildren; ci++) {
        PFILE_RECORD_HEADER CR = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
        if (!NT_SUCCESS(ReadFileRecord(Vcb, Children[ci], CR))) { free(CR); continue; }
        Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)CR + CR->AttributeOffset);
        while (Attr->Type != AttributeEnd && Attr->Length > 0 &&
               (ULONG_PTR)Attr < (ULONG_PTR)CR + CR->BytesInUse)
        {
            if (Attr->Type == AttributeFileName && !Attr->IsNonResident) {
                PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)((ULONG_PTR)Attr + Attr->Resident.ValueOffset);
                int k; char nm[64];
                for (k = 0; k < Fn->NameLength && k < 63; k++) nm[k] = (char)Fn->Name[k];
                nm[k] = 0;
                printf(" c%llu:%s(ns%u,i%u,pref%llu)", (unsigned long long)Children[ci],
                       nm, Fn->NameType, Attr->Instance,
                       (unsigned long long)(Fn->DirectoryFileReferenceNumber & NTFS_MFT_MASK));
            }
            Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)Attr + Attr->Length);
        }
        free(CR);
    }
    printf("\n");
    free(FR);
}

static USHORT
GetLinkCount(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex, USHORT *FlagsOut)
{
    PFILE_RECORD_HEADER FR = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    USHORT lc = 0xFFFF;
    if (NT_SUCCESS(ReadFileRecord(Vcb, MftIndex, FR))) {
        lc = FR->LinkCount;
        if (FlagsOut) *FlagsOut = FR->Flags;
    } else if (FlagsOut) {
        *FlagsOut = 0;
    }
    free(FR);
    return lc;
}

/* Create a fresh single-link file in the root directory the way the create
 * path lays records out: $STANDARD_INFORMATION + $FILE_NAME + empty $DATA,
 * allocated via AddNewMftEntry, indexed via NtfsAddFilenameToDirectory. */
static NTSTATUS
CreateFileInRoot(PDEVICE_EXTENSION Vcb, const char *name, ULONGLONG *IdxOut)
{
    PFILE_RECORD_HEADER FR = NtfsCreateEmptyFileRecord(Vcb);
    PNTFS_ATTR_RECORD Attr;
    UCHAR FnBuf[FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + 64 * sizeof(WCHAR)];
    PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)FnBuf;
    UNICODE_STRING NameU;
    WCHAR NameW[64];
    ULONG FnLen;
    NTSTATUS Status;
    ULONGLONG Idx;

    if (!FR) return STATUS_INSUFFICIENT_RESOURCES;

    Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    AddStandardInformation(FR, Attr, 0);

    MakeUString(&NameU, NameW, name);
    memset(FnBuf, 0, sizeof(FnBuf));
    Fn->DirectoryFileReferenceNumber = ((ULONGLONG)NTFS_FILE_ROOT << 48) | NTFS_FILE_ROOT;
    Fn->NameLength = (UCHAR)(NameU.Length / sizeof(WCHAR));
    Fn->NameType = (!RtlIsNameLegalDOS8Dot3(&NameU, NULL, NULL))
                       ? NTFS_FILE_NAME_POSIX : NTFS_FILE_NAME_WIN32_AND_DOS;
    memcpy(Fn->Name, NameU.Buffer, NameU.Length);
    FnLen = FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + NameU.Length;

    Status = AddResidentAttribute(Vcb, FR, AttributeFileName, NULL, 0, Fn, FnLen);
    if (!NT_SUCCESS(Status)) { free(FR); return Status; }
    /* mark the name indexed, as the real create path does */
    {
        PNTFS_ATTR_RECORD W = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
        while (W->Type != AttributeEnd) {
            if (W->Type == AttributeFileName)
                W->Resident.Flags = RA_INDEXED;
            W = (PNTFS_ATTR_RECORD)((ULONG_PTR)W + W->Length);
        }
    }

    Status = AddResidentAttribute(Vcb, FR, AttributeData, NULL, 0, NULL, 0);
    if (!NT_SUCCESS(Status)) { free(FR); return Status; }

    FR->LinkCount = 1;

    Status = AddNewMftEntry(FR, Vcb, &Idx, TRUE);
    if (!NT_SUCCESS(Status)) { free(FR); return Status; }

    Status = NtfsAddFilenameToDirectory(Vcb, NTFS_FILE_ROOT,
                                        ((ULONGLONG)FR->SequenceNumber << 48) | Idx,
                                        Fn, FALSE);
    free(FR);
    if (!NT_SUCCESS(Status)) return Status;

    *IdxOut = Idx;
    return STATUS_SUCCESS;
}

/* Add one hard link through the driver's FileLinkInformation flow. */
static NTSTATUS
AddLink(PDEVICE_EXTENSION Vcb, ULONGLONG TargetIdx, const char *targetName,
        const char *linkName, BOOLEAN CaseSensitive)
{
    PNTFS_FCB Fcb = (PNTFS_FCB)calloc(1, sizeof(NTFS_FCB));
    UNICODE_STRING NameU;
    WCHAR NameW[64];
    char path[80];
    NTSTATUS Status;

    Fcb->Vcb = Vcb;
    Fcb->MFTIndex = TargetIdx;
    snprintf(path, sizeof(path), "\\%s", targetName);
    AsciiToW(Fcb->PathName, path);
    Fcb->ObjectName = wcsrchr(Fcb->PathName, '\\');

    MakeUString(&NameU, NameW, linkName);
    Status = NtfsLinkFileRecord(Vcb, Fcb, NTFS_FILE_ROOT, &NameU, FALSE, CaseSensitive);
    free(Fcb);
    return Status;
}

/* Delete one name through the exact cleanup.c call shape. */
static NTSTATUS
DeleteName(PDEVICE_EXTENSION Vcb, const char *name)
{
    UNICODE_STRING Path;
    WCHAR PathBuf[80];
    char full[80];
    PFILE_RECORD_HEADER Rec = NULL;
    ULONGLONG Idx = 0;
    PNTFS_FCB Fcb;
    NTSTATUS Status;

    snprintf(full, sizeof(full), "\\%s", name);
    MakeUString(&Path, PathBuf, full);
    Status = NtfsLookupFile(Vcb, &Path, FALSE, &Rec, &Idx);
    if (!NT_SUCCESS(Status))
        return Status;

    Fcb = (PNTFS_FCB)calloc(1, sizeof(NTFS_FCB));
    Fcb->Vcb = Vcb;
    Fcb->MFTIndex = Idx;
    Fcb->LinkCount = Rec->LinkCount;
    AsciiToW(Fcb->PathName, full);
    Fcb->ObjectName = wcsrchr(Fcb->PathName, '\\');
    ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, Rec);

    Status = NtfsDeleteFileRecord(Vcb, Fcb, NULL, 0, FALSE);
    free(Fcb);
    return Status;
}

/* ---- test groups ---- */

typedef struct {
    const char *target;
    char links[23][32];
    int nlinks;
    BOOLEAN caseSensitive;
    ULONGLONG idx;
} GROUP;

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_hardlink_groups.img";
    char cmd[256];
    GROUP groups[3];
    int gi, i;

    setbuf(stdout, NULL);

    memset(groups, 0, sizeof(groups));
    groups[0].target = "t";
    groups[0].nlinks = 23;
    groups[0].caseSensitive = FALSE;
    for (i = 0; i < 23; i++) sprintf(groups[0].links[i], "l%d", i + 1);

    groups[1].target = "tgt2";
    groups[1].nlinks = 22;
    groups[1].caseSensitive = FALSE;
    for (i = 0; i < 22; i++) sprintf(groups[1].links[i], "LongNameAliasNumber%d", i + 1);

    groups[2].target = "tc";
    groups[2].nlinks = 10;
    groups[2].caseSensitive = TRUE;   /* POSIX namespace */
    for (i = 0; i < 10; i++) sprintf(groups[2].links[i], "PosixCaseName%d", i + 1);

    /* 512-byte clusters, 1KB records: spills and index splits come fast. */
    snprintf(cmd, sizeof(cmd),
             "dd if=/dev/zero of=%s bs=1M count=64 status=none 2>/dev/null && "
             "mkntfs -F -s 512 -c 512 -L HlGroups %s >/dev/null 2>&1",
             imgpath, imgpath);
    if (system(cmd) != 0) { fprintf(stderr, "mkntfs failed\n"); return 2; }

    g_disk_fd = open(imgpath, O_RDWR);
    if (g_disk_fd < 0) { perror("open image"); return 2; }

    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 4096, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "InitVcb failed 0x%x\n", (unsigned)Status); return 2; }
    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "SetupMft failed 0x%x\n", (unsigned)Status); return 2; }

    /* ---- create phase ---- */
    printf("== create phase ==\n");
    for (gi = 0; gi < 3; gi++) {
        GROUP *g = &groups[gi];

        Status = CreateFileInRoot(&Vcb, g->target, &g->idx);
        if (!NT_SUCCESS(Status)) {
            printf("  FAIL: create target '%s' 0x%x\n", g->target, (unsigned)Status);
            return 2;
        }
        CHECK(GetLinkCount(&Vcb, g->idx, NULL) == 1,
              "'%s': LinkCount after create != 1", g->target);

        for (i = 0; i < g->nlinks; i++) {
            ULONG expect = (ULONG)(i + 2);
            USHORT lc;
            ULONG walked;

            Status = AddLink(&Vcb, g->idx, g->target, g->links[i], g->caseSensitive);
            CHECK(NT_SUCCESS(Status), "link '%s' -> '%s' failed 0x%x",
                  g->links[i], g->target, (unsigned)Status);
            if (!NT_SUCCESS(Status)) continue;

            lc = GetLinkCount(&Vcb, g->idx, NULL);
            walked = CountNames(&Vcb, g->idx, g->target);
            CHECK(lc == expect, "'%s' after link '%s': LinkCount=%u expected %u",
                  g->target, g->links[i], lc, expect);
            CHECK(walked == expect, "'%s' after link '%s': %u names on disk, expected %u",
                  g->target, g->links[i], walked, expect);
        }
        printf("  group '%s': %d links, LinkCount=%u names=%u\n",
               g->target, g->nlinks, GetLinkCount(&Vcb, g->idx, NULL),
               CountNames(&Vcb, g->idx, g->target));
    }

    if (g_fail) { printf("FAIL: %d create-phase checks failed\n", g_fail); return 1; }

    /* Snapshot the maximum-fill state (base records at/near BytesInUse
     * capacity, complete attribute lists, split dir index) for external
     * validation with the harness chkdsk and ntfs-3g tools. */
    fsync(g_disk_fd);
    snprintf(cmd, sizeof(cmd), "cp %s %s.full", imgpath, imgpath);
    if (system(cmd) != 0)
        printf("  (snapshot copy failed - external max-fill validation skipped)\n");

    /* ---- delete phase: every name via the cleanup.c call shape ---- */
    printf("== delete phase ==\n");
    for (gi = 0; gi < 3; gi++) {
        GROUP *g = &groups[gi];
        int remaining = g->nlinks + 1;

        /* delete the target's own name FIRST (the hlt log showed the delete
         * of 't' itself failing), then the links */
        for (i = -1; i < g->nlinks; i++) {
            const char *nm = (i < 0) ? g->target : g->links[i];
            USHORT lc, flags = 0;

            Status = DeleteName(&Vcb, nm);
            CHECK(NT_SUCCESS(Status), "delete '%s' failed 0x%x", nm, (unsigned)Status);
            if (!NT_SUCCESS(Status)) {
                if (getenv("HLG_DEBUG")) {
                    UNICODE_STRING NmU;
                    WCHAR NmW[64];
                    NTSTATUS S2;
                    DumpGroupState(&Vcb, g->idx, nm);
                    MakeUString(&NmU, NmW, nm);
                    S2 = NtfsRemoveFilenameFromDirectory(&Vcb, NTFS_FILE_ROOT,
                                                         g->idx, &NmU, FALSE);
                    printf("  probe NtfsRemoveFilenameFromDirectory('%s') = 0x%x\n",
                           nm, (unsigned)S2);
                }
                if (getenv("HLG_STOP")) {
                    printf("stopping at first delete failure ('%s') for offline inspection\n", nm);
                    return 1;
                }
                continue;
            }
            remaining--;

            lc = GetLinkCount(&Vcb, g->idx, &flags);
            if (remaining > 0) {
                CHECK((flags & FRH_IN_USE) != 0, "'%s': record freed too early", nm);
                CHECK(lc == (USHORT)remaining,
                      "after delete '%s': LinkCount=%u expected %u", nm, lc, remaining);
                CHECK(CountNames(&Vcb, g->idx, nm) == (ULONG)remaining,
                      "after delete '%s': name walk != %u", nm, remaining);
            } else {
                CHECK((flags & FRH_IN_USE) == 0,
                      "'%s': record still FRH_IN_USE after last-name delete", nm);
                CHECK(lc == 0, "'%s': LinkCount=%u after last-name delete", nm, lc);
            }
        }
    }

    /* ---- verify: nothing resolvable ---- */
    for (gi = 0; gi < 3; gi++) {
        GROUP *g = &groups[gi];
        for (i = -1; i < g->nlinks; i++) {
            const char *nm = (i < 0) ? g->target : g->links[i];
            UNICODE_STRING Path;
            WCHAR PathBuf[80];
            char full[80];
            PFILE_RECORD_HEADER Rec = NULL;
            ULONGLONG Idx = 0;

            snprintf(full, sizeof(full), "\\%s", nm);
            MakeUString(&Path, PathBuf, full);
            Status = NtfsLookupFile(&Vcb, &Path, FALSE, &Rec, &Idx);
            CHECK(Status == STATUS_OBJECT_NAME_NOT_FOUND,
                  "'%s' still resolvable after delete (0x%x)", full, (unsigned)Status);
            if (NT_SUCCESS(Status))
                ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
        }
    }

    if (g_fail) {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: hardlink group lifecycle (create/LinkCount/delete) clean\n");
    return 0;
}
