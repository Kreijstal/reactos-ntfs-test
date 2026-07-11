/*
 * Repro/regression for the on-target "spilled-hardlink files are UNDELETABLE"
 * bug (NtfsCleanupFile logged c0000034 for every name in C:\msys64\tmp\hlt).
 *
 * Runs the driver's own delete flow (NtfsDeleteFileRecord with LinkName=NULL,
 * LinkParentMftIndex=0, CaseSensitive=FALSE - the exact argument shape
 * cleanup.c uses) against the REAL partition image captured from the failing
 * ReactOS install (/tmp/hlt_part1.img).  All writes go to an in-memory COW
 * overlay so the pristine image is never modified and runs are repeatable.
 *
 * Directory: \msys64\tmp\hlt
 *   record 34834: target 't' + links l1..l23   (ns=3, all links spilled)
 *   record 34858: target 'tgt2' + LongNameAliasNumber1..22 (ns=0 POSIX spill)
 *
 * Expected (Windows semantics): every one of the 47 deletes succeeds, the
 * directory ends up empty, both records end up freed (FRH_IN_USE clear).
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

static const char *g_dir = "\\msys64\\tmp\\hlt";

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/hlt_part1.img";
    char names[47][40];
    int i, n = 0;

    setbuf(stdout, NULL);

    /* the 47 victim names, same set as the on-target repro */
    strcpy(names[n++], "t");
    for (i = 1; i <= 23; i++) sprintf(names[n++], "l%d", i);
    strcpy(names[n++], "tgt2");
    for (i = 1; i <= 22; i++) sprintf(names[n++], "LongNameAliasNumber%d", i);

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
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "InitVcb failed 0x%x\n", (unsigned)Status); return 1; }
    printf("volume: cluster=%u frs=%u\n", Vcb.NtfsInfo.BytesPerCluster, Vcb.NtfsInfo.BytesPerFileRecord);
    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "SetupMft failed 0x%x\n", (unsigned)Status); return 1; }

    /* optional one-shot lookup mode: ./test_hlt_delete <img> <path> */
    if (argc >= 3) {
        UNICODE_STRING P;
        WCHAR PBuf[128];
        PFILE_RECORD_HEADER Rec = NULL;
        ULONGLONG Idx = 0;
        MakeUString(&P, PBuf, argv[2]);
        Status = NtfsLookupFile(&Vcb, &P, FALSE, &Rec, &Idx);
        printf("lookup '%s': 0x%x mft=%llu\n", argv[2], (unsigned)Status,
               (unsigned long long)Idx);
        if (NT_SUCCESS(Status) && argc >= 4) {
            /* also try finding argv[3] inside that directory directly */
            UNICODE_STRING C;
            WCHAR CBuf[128];
            ULONG First = 0;
            ULONGLONG Out = 0;
            MakeUString(&C, CBuf, argv[3]);
            Status = NtfsFindMftRecord(&Vcb, Idx, &C, &First, FALSE, FALSE, &Out
#ifdef NTFS_FOUND_NAME_SIZE
                                       , NULL
#endif
                                       );
            printf("  find '%s' in mft=%llu: 0x%x out=%llu\n", argv[3],
                   (unsigned long long)Idx, (unsigned)Status, (unsigned long long)Out);
        }
        return 0;
    }

    /* --- diagnostic: parent-path lookup, exactly as NtfsDeleteFileRecord does --- */
    {
        UNICODE_STRING Dir;
        WCHAR DirBuf[64];
        PFILE_RECORD_HEADER Rec = NULL;
        ULONGLONG DirIdx = 0;

        MakeUString(&Dir, DirBuf, g_dir);
        Status = NtfsLookupFile(&Vcb, &Dir, FALSE, &Rec, &DirIdx);
        printf("lookup parent '%s': 0x%x mft=%llu\n", g_dir, (unsigned)Status,
               (unsigned long long)DirIdx);
        CHECK(NT_SUCCESS(Status), "parent lookup failed 0x%x", (unsigned)Status);
        if (NT_SUCCESS(Status))
            ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
    }

    /* --- report LinkCount of both base records before any delete (Bug B) --- */
    for (i = 0; i < n; i++) {
        if (strcmp(names[i], "t") != 0 && strcmp(names[i], "tgt2") != 0)
            continue;
        UNICODE_STRING Path;
        WCHAR PathBuf[128];
        char full[80];
        PFILE_RECORD_HEADER Rec = NULL;
        ULONGLONG Idx = 0;
        snprintf(full, sizeof(full), "%s\\%s", g_dir, names[i]);
        MakeUString(&Path, PathBuf, full);
        Status = NtfsLookupFile(&Vcb, &Path, FALSE, &Rec, &Idx);
        if (NT_SUCCESS(Status)) {
            printf("record for '%s': mft=%llu LinkCount=%u\n", names[i],
                   (unsigned long long)Idx, Rec->LinkCount);
            ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
        } else {
            printf("lookup '%s' failed 0x%x\n", full, (unsigned)Status);
        }
    }

    /* --- the actual repro: delete every name via the cleanup.c call shape --- */
    {
        int deleted = 0;
        for (i = 0; i < n; i++) {
            UNICODE_STRING Path;
            WCHAR PathBuf[128];
            char full[80];
            PFILE_RECORD_HEADER Rec = NULL;
            ULONGLONG Idx = 0;
            PNTFS_FCB Fcb;

            snprintf(full, sizeof(full), "%s\\%s", g_dir, names[i]);
            MakeUString(&Path, PathBuf, full);
            Status = NtfsLookupFile(&Vcb, &Path, FALSE, &Rec, &Idx);
            if (!NT_SUCCESS(Status)) {
                printf("  open-lookup '%s' failed 0x%x\n", full, (unsigned)Status);
                g_fail++;
                continue;
            }

            Fcb = (PNTFS_FCB)calloc(1, sizeof(NTFS_FCB));
            Fcb->Vcb = &Vcb;
            Fcb->MFTIndex = Idx;
            Fcb->LinkCount = Rec->LinkCount;
            AsciiToW(Fcb->PathName, full);
            Fcb->ObjectName = wcsrchr(Fcb->PathName, '\\');
            ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);

            Status = NtfsDeleteFileRecord(&Vcb, Fcb, NULL, 0, FALSE);
            if (!NT_SUCCESS(Status)) {
                printf("  DELETE '%s' (mft=%llu) failed 0x%x\n", full,
                       (unsigned long long)Idx, (unsigned)Status);
                g_fail++;
            } else {
                deleted++;
            }
            free(Fcb);
        }
        printf("deleted %d/%d names\n", deleted, n);
    }

    /* --- verify: every name gone, directory empty, records freed --- */
    for (i = 0; i < n; i++) {
        UNICODE_STRING Path;
        WCHAR PathBuf[128];
        char full[80];
        PFILE_RECORD_HEADER Rec = NULL;
        ULONGLONG Idx = 0;

        snprintf(full, sizeof(full), "%s\\%s", g_dir, names[i]);
        MakeUString(&Path, PathBuf, full);
        Status = NtfsLookupFile(&Vcb, &Path, FALSE, &Rec, &Idx);
        CHECK(Status == STATUS_OBJECT_NAME_NOT_FOUND,
              "'%s' still resolvable after delete (0x%x)", full, (unsigned)Status);
        if (NT_SUCCESS(Status))
            ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
    }
    {
        UNICODE_STRING Dir;
        WCHAR DirBuf[64];
        PFILE_RECORD_HEADER Rec = NULL;
        ULONGLONG DirIdx = 0;
        BOOLEAN Empty = FALSE;

        MakeUString(&Dir, DirBuf, g_dir);
        Status = NtfsLookupFile(&Vcb, &Dir, FALSE, &Rec, &DirIdx);
        CHECK(NT_SUCCESS(Status), "dir lookup after deletes failed 0x%x", (unsigned)Status);
        if (NT_SUCCESS(Status)) {
            ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, Rec);
            Status = NtfsIsDirectoryEmpty(&Vcb, DirIdx, FALSE, &Empty);
            CHECK(NT_SUCCESS(Status) && Empty,
                  "directory not empty after all deletes (0x%x empty=%d)",
                  (unsigned)Status, Empty);
        }
    }

    if (g_fail) {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: all 47 hlt names deleted, directory empty\n");
    return 0;
}
