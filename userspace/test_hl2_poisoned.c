/*
 * Regression on the REAL captured hl2 evidence image (/tmp/hl2_part.img):
 * C:\msys64\tmp\hl2 holds 40 POSIX-namespace hard-link names
 * (VeryLongHardLinkAliasName1..40) whose $FILE_NAMEs ALL live in
 * $ATTRIBUTE_LIST child records - the base record (MFT 34834, links=40)
 * carries no $FILE_NAME at all.  That state is legal NTFS, but the driver
 * used to treat the names as nonexistent:
 *   - open/stat by name returned STATUS_OBJECT_NAME_NOT_FOUND (dangling-dir
 *     symptom; GetBestFileNameFromRecord searched the base record only), and
 *   - user-mode rm -rf of the directory crashed while chewing on the
 *     resulting inconsistency (readdir shows names that cannot be opened).
 *
 * Asserts:
 *   1. enumeration of the directory is well-formed and yields exactly the 40
 *      names, every entry structurally valid (the NtQueryDirectoryFile
 *      feed);
 *   2. every enumerated name is openable: index lookup succeeds AND the
 *      FCB-creation name fetch (GetBestFileNameFromRecord with a spill
 *      buffer) produces a $FILE_NAME;
 *   3. rm's exact sequence - readdir once, then unlink each name in that
 *      order - drains the directory; the record is freed at the end.
 *
 * The image is read-only; all writes go to an in-memory COW overlay
 * (same stubs as test_hlt_delete.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs.h"

/* ---- COW-overlay disk stubs ---- */

static int g_disk_fd = -1;

static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

#define OV_BLOCK 4096ULL
#define OV_BUCKETS (1u << 20)

typedef struct OvEntry {
    ULONGLONG blk;
    struct OvEntry *next;
    UCHAR data[OV_BLOCK];
} OvEntry;

static OvEntry *g_ov[OV_BUCKETS];

static OvEntry *OvFind(ULONGLONG blk)
{
    OvEntry *e = g_ov[(blk * 2654435761u) & (OV_BUCKETS - 1)];
    while (e && e->blk != blk)
        e = e->next;
    return e;
}

static OvEntry *OvGetOrCreate(ULONGLONG blk)
{
    OvEntry *e = OvFind(blk);
    ULONG h;
    if (e)
        return e;
    e = (OvEntry *)malloc(sizeof(OvEntry));
    if (!e)
        return NULL;
    e->blk = blk;
    if (pread(g_disk_fd, e->data, OV_BLOCK, blk * OV_BLOCK) < 0)
        memset(e->data, 0, OV_BLOCK);
    h = (blk * 2654435761u) & (OV_BUCKETS - 1);
    e->next = g_ov[h];
    g_ov[h] = e;
    return e;
}

NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                      ULONG Length, ULONG SectorSize, PUCHAR Buffer, BOOLEAN Override)
{
    (void)DeviceObject; (void)SectorSize; (void)Override;
    if (g_disk_fd < 0) return STATUS_UNSUCCESSFUL;
    ssize_t r = pread(g_disk_fd, Buffer, Length, StartingOffset);
    if (r < 0) return STATUS_UNSUCCESSFUL;
    if ((ULONG)r < Length) return STATUS_END_OF_FILE;
    /* patch in dirty overlay blocks */
    {
        ULONGLONG first = (ULONGLONG)StartingOffset / OV_BLOCK;
        ULONGLONG last = ((ULONGLONG)StartingOffset + Length - 1) / OV_BLOCK;
        ULONGLONG b;
        for (b = first; b <= last; b++) {
            OvEntry *e = OvFind(b);
            if (e) {
                ULONGLONG bs = b * OV_BLOCK, be = bs + OV_BLOCK;
                ULONGLONG cs = bs > (ULONGLONG)StartingOffset ? bs : (ULONGLONG)StartingOffset;
                ULONGLONG ce = be < (ULONGLONG)StartingOffset + Length ? be : (ULONGLONG)StartingOffset + Length;
                memcpy(Buffer + (cs - StartingOffset), e->data + (cs - bs), ce - cs);
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                       ULONG Length, ULONG SectorSize, const PUCHAR Buffer)
{
    (void)DeviceObject; (void)SectorSize;
    if (g_disk_fd < 0) return STATUS_MEDIA_WRITE_PROTECTED;
    ULONGLONG first = (ULONGLONG)StartingOffset / OV_BLOCK;
    ULONGLONG last = ((ULONGLONG)StartingOffset + Length - 1) / OV_BLOCK;
    ULONGLONG b;
    for (b = first; b <= last; b++) {
        OvEntry *e = OvGetOrCreate(b);
        if (!e) return STATUS_INSUFFICIENT_RESOURCES;
        ULONGLONG bs = b * OV_BLOCK, be = bs + OV_BLOCK;
        ULONGLONG cs = bs > (ULONGLONG)StartingOffset ? bs : (ULONGLONG)StartingOffset;
        ULONGLONG ce = be < (ULONGLONG)StartingOffset + Length ? be : (ULONGLONG)StartingOffset + Length;
        memcpy(e->data + (cs - bs), Buffer + (cs - StartingOffset), ce - cs);
    }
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


static const char *g_dir = "\\msys64\\tmp\\hl2";

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* Enumerate one directory the way NtfsQueryDirectory feeds
 * NtQueryDirectoryFile: NtfsFindFileAt with a "*" pattern and an advancing
 * b-tree ordinal.  Validates every returned entry; returns count or -1. */
#define MAX_ENUM 128
static int
EnumDir(PDEVICE_EXTENSION Vcb, ULONGLONG DirMft, char names[][64], int max)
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
        int k;

        memset(Found, 0xEE, NTFS_FOUND_NAME_SIZE);
        Status = NtfsFindFileAt(Vcb, &Pattern, &BTreeEntry, &FileRecord,
                                &MftIndex, DirMft, FALSE, Found);
        if (!NT_SUCCESS(Status))
            break;

        /* structural validation of the entry the driver would serve */
        CHECK(Found->NameLength > 0 && Found->NameLength <= 255,
              "enum entry %lu: bad NameLength %u", BTreeEntry, Found->NameLength);
        CHECK(Found->NameType <= NTFS_FILE_NAME_WIN32_AND_DOS,
              "enum entry %lu: bad NameType %u", BTreeEntry, Found->NameType);
        CHECK(FileRecord->Flags & FRH_IN_USE,
              "enum entry %lu: record %llu not in use", BTreeEntry,
              (unsigned long long)MftIndex);
        /* the record the entry references must yield $STANDARD_INFORMATION
         * (NtfsGetBothDirectoryInformation consumes it) */
        CHECK(GetStandardInformationFromRecord(Vcb, FileRecord) != NULL,
              "enum entry %lu: no $STANDARD_INFORMATION", BTreeEntry);

        if (count < max) {
            for (k = 0; k < Found->NameLength && k < 63; k++)
                names[count][k] = (char)Found->Name[k];
            names[count][k] = 0;
            count++;
        }

        ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, FileRecord);
        BTreeEntry++;
    }

    free(Found);
    return count;
}

/* Open/stat simulation: lookup + the NtfsMakeFCBFromDirEntry name fetch. */
static int
StatName(PDEVICE_EXTENSION Vcb, const char *name)
{
    UNICODE_STRING Path;
    WCHAR PathBuf[128];
    char full[128];
    PFILE_RECORD_HEADER Rec = NULL;
    ULONGLONG Idx = 0;
    PFILENAME_ATTRIBUTE Best;
    static UCHAR SpillBuf[NTFS_FOUND_NAME_SIZE];
    NTSTATUS Status;

    snprintf(full, sizeof(full), "%s\\%s", g_dir, name);
    MakeUString(&Path, PathBuf, full);
    Status = NtfsLookupFile(Vcb, &Path, FALSE, &Rec, &Idx);
    if (!NT_SUCCESS(Status))
        return -1;

    Best = GetBestFileNameFromRecord(Vcb, Rec, (PFILENAME_ATTRIBUTE)SpillBuf);
    ExFreeToNPagedLookasideList(&Vcb->FileRecLookasideList, Rec);
    return (Best != NULL) ? 0 : -2;
}

static NTSTATUS
DeleteName(PDEVICE_EXTENSION Vcb, const char *name)
{
    UNICODE_STRING Path;
    WCHAR PathBuf[128];
    char full[128];
    PFILE_RECORD_HEADER Rec = NULL;
    ULONGLONG Idx = 0;
    PNTFS_FCB Fcb;
    NTSTATUS Status;

    snprintf(full, sizeof(full), "%s\\%s", g_dir, name);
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

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/hl2_part.img";
    static char names[MAX_ENUM][64];
    ULONGLONG DirIdx = 0, FileIdx = 0;
    int i, n;

    setbuf(stdout, NULL);

    g_disk_fd = open(imgpath, O_RDONLY);
    if (g_disk_fd < 0)
    {
        /* The captured evidence image is optional: without it there is
         * nothing to verify, so skip (exit 0) instead of failing. */
        printf("SKIP: evidence image %s not available; nothing to verify\n", imgpath);
        return 0;
    }

    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 4096, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "InitVcb failed 0x%x\n", (unsigned)Status); return 2; }
    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "SetupMft failed 0x%x\n", (unsigned)Status); return 2; }

    /* resolve the poisoned directory */
    {
        UNICODE_STRING Dir;
        WCHAR DirBuf[64];
        PFILE_RECORD_HEADER Rec = NULL;

        MakeUString(&Dir, DirBuf, g_dir);
        Status = NtfsLookupFile(&Vcb, &Dir, FALSE, &Rec, &DirIdx);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "dir lookup failed 0x%x\n", (unsigned)Status);
            return 2;
        }
        ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
        printf("dir '%s' = MFT %llu\n", g_dir, (unsigned long long)DirIdx);
    }

    /* 1. enumeration: well-formed, exactly the 40 names */
    n = EnumDir(&Vcb, DirIdx, names, MAX_ENUM);
    printf("enumeration: %d entries\n", n);
    CHECK(n == 40, "expected 40 index entries, got %d", n);
    for (i = 0; i < n; i++) {
        CHECK(strncmp(names[i], "VeryLongHardLinkAliasName", 25) == 0,
              "unexpected entry '%s'", names[i]);
    }

    /* 2. every enumerated name must be openable/stat-able */
    for (i = 0; i < n; i++) {
        int sr = StatName(&Vcb, names[i]);
        CHECK(sr == 0, "'%s' not openable (rc=%d: %s)", names[i], sr,
              sr == -1 ? "lookup failed" : "no $FILE_NAME for FCB");
        if (i > 0 && sr != 0 && g_fail > 3) { printf("  (...)\n"); break; }
    }

    /* record identity + LinkCount sanity */
    {
        UNICODE_STRING Path;
        WCHAR PathBuf[128];
        char full[128];
        PFILE_RECORD_HEADER Rec = NULL;

        snprintf(full, sizeof(full), "%s\\%s", g_dir, "VeryLongHardLinkAliasName1");
        MakeUString(&Path, PathBuf, full);
        Status = NtfsLookupFile(&Vcb, &Path, FALSE, &Rec, &FileIdx);
        if (NT_SUCCESS(Status)) {
            CHECK(Rec->LinkCount == 40, "LinkCount=%u expected 40", Rec->LinkCount);
            ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
        }
    }

    if (g_fail) { printf("FAIL: %d check(s) failed (pre-delete)\n", g_fail); return 1; }

    /* 3. rm -rf semantics: unlink every name in readdir order */
    for (i = 0; i < n; i++) {
        Status = DeleteName(&Vcb, names[i]);
        CHECK(NT_SUCCESS(Status), "unlink '%s' failed 0x%x", names[i], (unsigned)Status);
        if (!NT_SUCCESS(Status)) break;
    }

    /* directory drained, record freed */
    {
        int m = EnumDir(&Vcb, DirIdx, names, MAX_ENUM);
        CHECK(m == 0, "%d entries remain after rm", m);
    }
    if (FileIdx != 0) {
        PFILE_RECORD_HEADER Rec = ExAllocateFromNPagedLookasideList(&Vcb.FileRecLookasideList);
        if (Rec && NT_SUCCESS(ReadFileRecord(&Vcb, FileIdx, Rec)))
            CHECK((Rec->Flags & FRH_IN_USE) == 0,
                  "record %llu still FRH_IN_USE after rm (links=%u)",
                  (unsigned long long)FileIdx, Rec->LinkCount);
        if (Rec) ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
    }

    if (g_fail) {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: poisoned hl2 dir enumerates well-formed, all names openable, rm drains it\n");
    return 0;
}
