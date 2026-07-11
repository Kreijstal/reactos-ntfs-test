/*
 * Repro/regression for the pacman tzdata hard-link failure family (Bug 3 of
 * the hl2 investigation) plus the readdir-order delete lifecycle (Bug 1).
 *
 * pacman's pattern that the plain 40+40 test misses: many link GROUPS whose
 * target files carry a few hundred bytes of DATA.  A ~700-byte resident
 * $DATA leaves the 1KB base record too full for a second $FILE_NAME, so the
 * FIRST hard link already needs the spill path - and the spill path used to
 * fail with STATUS_DISK_FULL because
 *   - creating the $ATTRIBUTE_LIST needs more room than the record has, and
 *   - NtfsEvictOneBaseFileName refused to evict the LAST base $FILE_NAME.
 *
 * Also covers Bug 1's producer end-to-end: names whose $FILE_NAMEs live only
 * in attribute-list children must remain STAT-able/OPEN-able
 * (GetBestFileNameFromRecord must follow the $ATTRIBUTE_LIST) and deletable
 * in readdir (collation) order.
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
    ULONGLONG Children[256];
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
                        NChildren < 256)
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
    ULONGLONG Children[256];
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
                        (It->MFTIndex & NTFS_MFT_MASK) != MftIndex && NChildren < 256)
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

/* Create a fresh single-link file in the root directory with SIZE bytes of
 * resident $DATA (pacman's zoneinfo files: a few hundred bytes each). */
static NTSTATUS
CreateFileWithData(PDEVICE_EXTENSION Vcb, const char *name, ULONG DataSize, ULONGLONG *IdxOut)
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
    PUCHAR Data;

    if (!FR) return STATUS_INSUFFICIENT_RESOURCES;

    Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    AddStandardInformation(FR, Attr, 0);

    MakeUString(&NameU, NameW, name);
    memset(FnBuf, 0, sizeof(FnBuf));
    Fn->DirectoryFileReferenceNumber = ((ULONGLONG)NTFS_FILE_ROOT << 48) | NTFS_FILE_ROOT;
    Fn->NameLength = (UCHAR)(NameU.Length / sizeof(WCHAR));
    Fn->NameType = (!RtlIsNameLegalDOS8Dot3(&NameU, NULL, NULL))
                       ? NTFS_FILE_NAME_POSIX : NTFS_FILE_NAME_WIN32_AND_DOS;
    Fn->DataSize = DataSize;
    Fn->AllocatedSize = ALIGN_UP_BY(DataSize, ATTR_RECORD_ALIGNMENT);
    memcpy(Fn->Name, NameU.Buffer, NameU.Length);
    FnLen = FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + NameU.Length;

    Status = AddResidentAttribute(Vcb, FR, AttributeFileName, NULL, 0, Fn, FnLen);
    if (!NT_SUCCESS(Status)) { free(FR); return Status; }
    {
        PNTFS_ATTR_RECORD W = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
        while (W->Type != AttributeEnd) {
            if (W->Type == AttributeFileName)
                W->Resident.Flags = RA_INDEXED;
            W = (PNTFS_ATTR_RECORD)((ULONG_PTR)W + W->Length);
        }
    }

    Data = (PUCHAR)malloc(DataSize ? DataSize : 1);
    memset(Data, 'z', DataSize);
    Status = AddResidentAttribute(Vcb, FR, AttributeData, NULL, 0, Data, DataSize);
    free(Data);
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

/* Simulate the open/stat path for one name: index lookup + the FCB-creation
 * name fetch (NtfsMakeFCBFromDirEntry's GetBestFileNameFromRecord).  Returns
 * 0 if the name is fully openable, -1 if the lookup failed, -2 if the record
 * resolved but no $FILE_NAME could be produced (the Bug-1 producer). */
static int
StatName(PDEVICE_EXTENSION Vcb, const char *name)
{
    UNICODE_STRING Path;
    WCHAR PathBuf[128];
    char full[100];
    PFILE_RECORD_HEADER Rec = NULL;
    ULONGLONG Idx = 0;
    PFILENAME_ATTRIBUTE Best;
    NTSTATUS Status;

    snprintf(full, sizeof(full), "\\%s", name);
    MakeUString(&Path, PathBuf, full);
    Status = NtfsLookupFile(Vcb, &Path, FALSE, &Rec, &Idx);
    if (!NT_SUCCESS(Status))
        return -1;

    {
        static UCHAR SpillBuf[NTFS_FOUND_NAME_SIZE];
        Best = GetBestFileNameFromRecord(Vcb, Rec, (PFILENAME_ATTRIBUTE)SpillBuf);
    }
    ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, Rec);
    return (Best != NULL) ? 0 : -2;
}

/* Enumerate the root directory exactly the way NtfsQueryDirectory does
 * (NtfsFindFileAt with a "*" pattern and an advancing b-tree ordinal),
 * validating every returned entry, and collect names matching our test
 * prefixes in readdir order.  Returns count, or -1 on malformed output. */
#define MAX_ENUM 512
static int
EnumRootReaddir(PDEVICE_EXTENSION Vcb, char names[][64], int max,
                const char *const *prefixes, int nprefixes)
{
    UNICODE_STRING Pattern;
    WCHAR Star[2] = { L'*', 0 };
    ULONG BTreeEntry = 0;
    PFILENAME_ATTRIBUTE Found;
    int count = 0;

    Pattern.Buffer = Star;
    Pattern.Length = sizeof(WCHAR);
    Pattern.MaximumLength = sizeof(WCHAR);

    Found = (PFILENAME_ATTRIBUTE)malloc(NTFS_FOUND_NAME_SIZE);

    for (;;) {
        PFILE_RECORD_HEADER FileRecord = NULL;
        ULONGLONG MftIndex = 0;
        NTSTATUS Status;
        int k, pi, match;
        char nm[64];

        memset(Found, 0xEE, NTFS_FOUND_NAME_SIZE);
        Status = NtfsFindFileAt(Vcb, &Pattern, &BTreeEntry, &FileRecord,
                                &MftIndex, NTFS_FILE_ROOT, FALSE, Found);
        if (!NT_SUCCESS(Status))
            break;

        /* every returned entry must be structurally sound */
        if (Found->NameLength == 0 || Found->NameLength > 255) {
            printf("  FAIL: enum entry %lu: bad NameLength %u\n",
                   BTreeEntry, Found->NameLength);
            free(Found);
            ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, FileRecord);
            return -1;
        }

        for (k = 0; k < Found->NameLength && k < 63; k++)
            nm[k] = (char)Found->Name[k];
        nm[k] = 0;

        match = 0;
        for (pi = 0; pi < nprefixes; pi++)
            if (strncmp(nm, prefixes[pi], strlen(prefixes[pi])) == 0)
                match = 1;
        if (match && count < max) {
            strcpy(names[count], nm);
            count++;
        }

        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, FileRecord);
        BTreeEntry++;
    }

    free(Found);
    return count;
}

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_pacman_linkgroups.img";
    char cmd[256];
    int i, gi;

    /* Bug-3 shape: several link groups; targets have RESIDENT data of
     * varying size (700 bytes ~= the tzdata case: base record too full for a
     * second $FILE_NAME the moment the first hard link arrives). */
    enum { NGROUPS = 6, NLINKS = 22 };
    static const ULONG DataSizes[NGROUPS] = { 700, 640, 512, 320, 128, 0 };
    static char targets[NGROUPS][64];
    static char links[NGROUPS][NLINKS][64];
    static ULONGLONG gidx[NGROUPS];

    /* Bug-1 shape: one target, 40 short + 40 long links, all in one dir. */
    enum { HLT = 40 };
    static char hl_names[1 + 2 * HLT][64];
    ULONGLONG hidx = 0;

    setbuf(stdout, NULL);

    for (gi = 0; gi < NGROUPS; gi++) {
        sprintf(targets[gi], "Zone%d", gi);           /* 8.3-legal, ns=3 */
        for (i = 0; i < NLINKS; i++) {
            if (i < NLINKS / 2)
                sprintf(links[gi][i], "Zn%d_%d", gi, i + 1);          /* short */
            else
                sprintf(links[gi][i], "Zone%dLongAliasName%d", gi, i + 1); /* long */
        }
    }

    strcpy(hl_names[0], "t");
    for (i = 0; i < HLT; i++) sprintf(hl_names[1 + i], "l%d", i + 1);
    for (i = 0; i < HLT; i++) sprintf(hl_names[1 + HLT + i], "VeryLongHardLinkAliasName%d", i + 1);

    snprintf(cmd, sizeof(cmd),
             "dd if=/dev/zero of=%s bs=1M count=64 status=none 2>/dev/null && "
             "mkntfs -F -s 512 -c 4096 -L PacGrp %s >/dev/null 2>&1",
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

    /* ===================== Bug-3: pacman link groups ===================== */
    printf("== pacman-shape create phase (%u groups x %u links, data-carrying targets) ==\n",
           (unsigned)NGROUPS, (unsigned)NLINKS);
    for (gi = 0; gi < NGROUPS; gi++) {
        Status = CreateFileWithData(&Vcb, targets[gi], DataSizes[gi], &gidx[gi]);
        if (!NT_SUCCESS(Status)) {
            printf("  FAIL: create '%s' (%lu bytes) 0x%x\n", targets[gi],
                   (unsigned long)DataSizes[gi], (unsigned)Status);
            g_fail++;
            continue;
        }

        for (i = 0; i < NLINKS; i++) {
            ULONG expect = (ULONG)(i + 2);
            USHORT lc;

            Status = AddLink(&Vcb, gidx[gi], targets[gi], links[gi][i], FALSE);
            CHECK(NT_SUCCESS(Status), "link '%s' -> '%s' (data=%lu) failed 0x%x",
                  links[gi][i], targets[gi], (unsigned long)DataSizes[gi], (unsigned)Status);
            if (!NT_SUCCESS(Status)) break;

            lc = GetLinkCount(&Vcb, gidx[gi], NULL);
            CHECK(lc == expect, "'%s' after link '%s': LinkCount=%u expected %u",
                  targets[gi], links[gi][i], lc, expect);
            CHECK(CountNames(&Vcb, gidx[gi], targets[gi]) == expect,
                  "'%s' after link '%s': name walk != %u", targets[gi], links[gi][i], expect);

            /* every name of the group must remain stat-able (pacman's
             * "could not get file information" regression) */
            {
                int sr = StatName(&Vcb, targets[gi]);
                CHECK(sr == 0, "stat '%s' after link '%s' -> %d", targets[gi], links[gi][i], sr);
                sr = StatName(&Vcb, links[gi][i]);
                CHECK(sr == 0, "stat new link '%s' -> %d", links[gi][i], sr);
            }
        }
        printf("  group '%s' (data=%lu): LinkCount=%u names=%u\n",
               targets[gi], (unsigned long)DataSizes[gi],
               GetLinkCount(&Vcb, gidx[gi], NULL), CountNames(&Vcb, gidx[gi], targets[gi]));
    }

    if (g_fail) { printf("FAIL: %d create-phase checks failed\n", g_fail); return 1; }

    /* ================= Bug-1: hl2 lifecycle in readdir order ============= */
    printf("== hl2-shape phase: t + %u short + %u long, delete in readdir order ==\n",
           (unsigned)HLT, (unsigned)HLT);
    Status = CreateFileWithData(&Vcb, "t", 3, &hidx);
    if (!NT_SUCCESS(Status)) { printf("  FAIL: create 't' 0x%x\n", (unsigned)Status); return 1; }
    for (i = 1; i < 1 + 2 * HLT; i++) {
        Status = AddLink(&Vcb, hidx, "t", hl_names[i], FALSE);
        CHECK(NT_SUCCESS(Status), "link '%s' failed 0x%x", hl_names[i], (unsigned)Status);
    }
    CHECK(GetLinkCount(&Vcb, hidx, NULL) == 1 + 2 * HLT,
          "hl2 target LinkCount=%u expected %u", GetLinkCount(&Vcb, hidx, NULL), 1 + 2 * HLT);

    if (g_fail) { printf("FAIL: %d hl2 create checks failed\n", g_fail); return 1; }

    /* rm -rf: readdir the whole directory once, then unlink in that order */
    {
        static char order[MAX_ENUM][64];
        static const char *hl_prefixes[] = { "t", "l", "VeryLongHardLinkAliasName" };
        int n, remaining;

        n = EnumRootReaddir(&Vcb, order, MAX_ENUM, hl_prefixes, 3);
        CHECK(n == 1 + 2 * HLT, "readdir found %d hl2 names, expected %u", n, 1 + 2 * HLT);
        if (n < 0) return 1;

        remaining = n;
        for (i = 0; i < n; i++) {
            USHORT lc, flags = 0;
            int j;

            Status = DeleteName(&Vcb, order[i]);
            CHECK(NT_SUCCESS(Status), "unlink '%s' (step %d) failed 0x%x",
                  order[i], i, (unsigned)Status);
            if (!NT_SUCCESS(Status)) continue;
            remaining--;

            lc = GetLinkCount(&Vcb, hidx, &flags);
            if (remaining > 0) {
                CHECK((flags & FRH_IN_USE) != 0, "record freed early at step %d", i);
                CHECK(lc == (USHORT)remaining, "step %d: LinkCount=%u expected %d",
                      i, lc, remaining);
                CHECK(CountNames(&Vcb, hidx, order[i]) == (ULONG)remaining,
                      "step %d: on-disk names != %d", i, remaining);

                /* index entries == remaining names, and EVERY remaining name
                 * must still be openable (the hl2 dangling-entry bug) */
                {
                    static char now[MAX_ENUM][64];
                    int m = EnumRootReaddir(&Vcb, now, MAX_ENUM, hl_prefixes, 3);
                    CHECK(m == remaining, "step %d: %d index entries, %d names remain",
                          i, m, remaining);
                    for (j = 0; j < m; j++) {
                        int sr = StatName(&Vcb, now[j]);
                        CHECK(sr == 0, "step %d: remaining '%s' not openable (%d)",
                              i, now[j], sr);
                        if (sr != 0) { i = n; break; }  /* fail fast, avoid 40x spam */
                    }
                }
            } else {
                CHECK((flags & FRH_IN_USE) == 0, "record still in use after last unlink");
            }
        }
    }

    /* ============ Bug-3 delete phase: everything, readdir order ========== */
    if (g_fail == 0) {
        static char order[MAX_ENUM][64];
        static const char *pfx[] = { "Zone", "Zn" };
        int n;

        printf("== pacman-shape delete phase ==\n");
        n = EnumRootReaddir(&Vcb, order, MAX_ENUM, pfx, 2);
        CHECK(n == NGROUPS * (1 + NLINKS), "readdir found %d group names, expected %u",
              n, (unsigned)(NGROUPS * (1 + NLINKS)));
        for (i = 0; i < n; i++) {
            Status = DeleteName(&Vcb, order[i]);
            CHECK(NT_SUCCESS(Status), "unlink '%s' failed 0x%x", order[i], (unsigned)Status);
        }
        for (gi = 0; gi < NGROUPS; gi++) {
            USHORT flags = 0;
            GetLinkCount(&Vcb, gidx[gi], &flags);
            CHECK((flags & FRH_IN_USE) == 0, "group '%s' record still in use", targets[gi]);
        }
    }

    if (g_fail) {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: pacman link groups + hl2 readdir-order lifecycle clean\n");
    return 0;
}
