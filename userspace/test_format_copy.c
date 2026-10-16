/*
 * Userspace NTFS format + file copy test with real data.
 *
 * 1. Creates a raw disk image
 * 2. Formats it with our mkntfs (from sdk/lib/fslib/ntfslib/)
 * 3. Opens it with the ReactOS NTFS driver code (via mock layer)
 * 4. Creates real MFT records with $DATA attributes
 * 5. Writes real file data using WriteAttribute
 * 6. Creates subdirectories using manual file record construction
 * 7. Creates files inside subdirectories
 * 8. Reads all file data back and verifies content
 *
 * Usage: ./test_format_copy [image.img]
 *        If no image given, creates /tmp/test_fmtcopy.img (64MB).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

#include "ntfs.h"

typedef struct _MKNTFS_PARAMS {
    ULONGLONG total_sectors;
    ULONG     sector_size;
    ULONG     cluster_size;
    ULONG     mft_record_size;
    ULONG     index_record_size;
    const WCHAR *label;
    ULONGLONG serial_number;
    ULONG     hidden_sectors;
    int       quick_format;
} MKNTFS_PARAMS;

typedef struct _MKNTFS_IO {
    void *context;
    int (*write)(void *ctx, ULONGLONG offset, const void *buf, ULONG length);
    int (*read)(void *ctx, ULONGLONG offset, void *buf, ULONG length);
    int (*flush)(void *ctx);
} MKNTFS_IO;

int mkntfs_format(const MKNTFS_IO *io, const MKNTFS_PARAMS *params);

static int g_disk_fd = -1;

static int img_write(void *ctx, ULONGLONG offset, const void *buf, ULONG length)
{
    (void)ctx;
    ssize_t w = pwrite(g_disk_fd, buf, length, (off_t)offset);
    return (w == (ssize_t)length) ? 0 : -1;
}

static int img_read(void *ctx, ULONGLONG offset, void *buf, ULONG length)
{
    (void)ctx;
    ssize_t r = pread(g_disk_fd, buf, length, (off_t)offset);
    return (r == (ssize_t)length) ? 0 : -1;
}

static int img_flush(void *ctx)
{
    (void)ctx;
    return fsync(g_disk_fd);
}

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

PFILE_RECORD_HEADER NtfsCreateEmptyFileRecord(PDEVICE_EXTENSION DeviceExt)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_RECORD NextAttribute;

    FileRecord = (PFILE_RECORD_HEADER)malloc(DeviceExt->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return NULL;

    memset(FileRecord, 0, DeviceExt->NtfsInfo.BytesPerFileRecord);

    FileRecord->Ntfs.Type = NRH_FILE_TYPE;
    FileRecord->Ntfs.UsaOffset = FIELD_OFFSET(FILE_RECORD_HEADER, MFTRecordNumber) + sizeof(ULONG);
    FileRecord->BytesAllocated = DeviceExt->NtfsInfo.BytesPerFileRecord;
    FileRecord->Ntfs.UsaCount = (FileRecord->BytesAllocated / DeviceExt->NtfsInfo.BytesPerSector) + 1;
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
    ULONG MftDataOffset = 0;
    Status = FindAttribute(Vcb, Mft0, AttributeData, L"", 0, &MftCtx, &MftDataOffset);
    if (!NT_SUCCESS(Status)) { free(Mft0); return Status; }
    Vcb->MFTContext = MftCtx;
    Vcb->MftDataOffset = MftDataOffset;

    /* Create a minimal stub FCB for the volume. IncreaseMftSize accesses
     * Vcb->VolumeFcb->MFTIndex to know which MFT record to update.
     * NTFS_FCB is defined in ntfs.h (typedef struct _FCB { ... } NTFS_FCB). */
    static NTFS_FCB VolumeFcb;   /* outlives SetupMft: the Vcb keeps a pointer to it */
    memset(&VolumeFcb, 0, sizeof(NTFS_FCB));
    VolumeFcb.MFTIndex = NTFS_FILE_MFT; /* MFT is always record 0 */
    Vcb->VolumeFcb = (struct _FCB *)&VolumeFcb;

    return STATUS_SUCCESS;
}

static void ascii_to_wchar(const char *ascii, WCHAR *out, int *out_len)
{
    int i;
    for (i = 0; ascii[i]; i++)
        out[i] = (WCHAR)(unsigned char)ascii[i];
    out[i] = 0;
    *out_len = i;
}

static NTSTATUS AddFileNameDirect(PFILE_RECORD_HEADER FileRecord,
                                  PNTFS_ATTR_RECORD AttributeAddress,
                                  ULONGLONG ParentMftIndex,
                                  const WCHAR *Name, USHORT NameLength,
                                  BOOLEAN IsDirectory)
{
    ULONG ResidentHeaderLength = FIELD_OFFSET(NTFS_ATTR_RECORD, Resident.Reserved) + sizeof(UCHAR);
    PFILENAME_ATTRIBUTE FileNameAttribute;
    ULONG FileRecordEnd = AttributeAddress->Length;
    ULONG NameBytes = NameLength * sizeof(WCHAR);

    if (AttributeAddress->Type != AttributeEnd)
        return STATUS_NOT_IMPLEMENTED;

    AttributeAddress->Type = AttributeFileName;
    AttributeAddress->Instance = FileRecord->NextAttributeNumber++;

    FileNameAttribute = (PFILENAME_ATTRIBUTE)((ULONG_PTR)AttributeAddress + ResidentHeaderLength);

    FileNameAttribute->CreationTime = 0;
    FileNameAttribute->ChangeTime = 0;
    FileNameAttribute->LastWriteTime = 0;
    FileNameAttribute->LastAccessTime = 0;

    FileNameAttribute->FileAttributes = IsDirectory ? NTFS_FILE_TYPE_DIRECTORY : NTFS_FILE_TYPE_ARCHIVE;
    FileNameAttribute->FileAttributes |= 0x20000000;

    FileNameAttribute->DirectoryFileReferenceNumber = ParentMftIndex;
    if (ParentMftIndex == NTFS_FILE_ROOT)
        FileNameAttribute->DirectoryFileReferenceNumber |= (ULONGLONG)NTFS_FILE_ROOT << 48;
    else
        FileNameAttribute->DirectoryFileReferenceNumber |= (ULONGLONG)FileRecord->SequenceNumber << 48;

    FileNameAttribute->NameLength = NameLength;
    FileNameAttribute->NameType = NTFS_FILE_NAME_WIN32;
    RtlCopyMemory(FileNameAttribute->Name, Name, NameBytes);

    FileRecord->LinkCount++;

    AttributeAddress->Length = ResidentHeaderLength +
        FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + NameBytes;
    AttributeAddress->Length = ALIGN_UP_BY(AttributeAddress->Length, ATTR_RECORD_ALIGNMENT);

    AttributeAddress->Resident.ValueLength = FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + NameBytes;
    AttributeAddress->Resident.ValueOffset = ResidentHeaderLength;
    AttributeAddress->Resident.Flags = RA_INDEXED;

    AttributeAddress = (PNTFS_ATTR_RECORD)((ULONG_PTR)AttributeAddress + AttributeAddress->Length);
    SetFileRecordEnd(FileRecord, AttributeAddress, FileRecordEnd);

    return STATUS_SUCCESS;
}

static NTSTATUS create_file_record(PDEVICE_EXTENSION Vcb,
                                   ULONGLONG ParentMftIndex,
                                   const WCHAR *Name, USHORT NameLength,
                                   BOOLEAN IsDirectory,
                                   ULONGLONG *OutMftIndex)
{
    NTSTATUS Status;
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_RECORD NextAttr;
    PFILENAME_ATTRIBUTE FilenameAttr;
    ULONGLONG FileMftIndex;

    FileRecord = NtfsCreateEmptyFileRecord(Vcb);
    if (!FileRecord) return STATUS_INSUFFICIENT_RESOURCES;

    if (IsDirectory)
        FileRecord->Flags |= FRH_DIRECTORY;

    NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FileRecord + FileRecord->AttributeOffset);
    Status = AddStandardInformation(FileRecord, NextAttr, 0x20 /* ARCHIVE */);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
    NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)NextAttr + NextAttr->Length);

    Status = AddFileNameDirect(FileRecord, NextAttr, ParentMftIndex, Name, NameLength, IsDirectory);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    {
        PNTFS_ATTR_RECORD fnAttrRec = (PNTFS_ATTR_RECORD)((ULONG_PTR)FileRecord + FileRecord->AttributeOffset);
        fnAttrRec = (PNTFS_ATTR_RECORD)((ULONG_PTR)fnAttrRec + fnAttrRec->Length);
        FilenameAttr = (PFILENAME_ATTRIBUTE)((ULONG_PTR)fnAttrRec + fnAttrRec->Resident.ValueOffset);
    }

    NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)NextAttr + NextAttr->Length);

    if (!IsDirectory) {
        Status = AddData(FileRecord, NextAttr);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
    }

    if (IsDirectory) {
        PB_TREE Tree;
        PINDEX_ROOT_ATTRIBUTE NewIndexRoot;
        ULONG MaxIndexRootSize, RootLength;

        Status = CreateEmptyBTree(&Tree);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

        MaxIndexRootSize = Vcb->NtfsInfo.BytesPerFileRecord
            - ((ULONG_PTR)NextAttr - (ULONG_PTR)FileRecord)
            - sizeof(ULONG) * 2;

        Status = CreateIndexRootFromBTree(Vcb, Tree, MaxIndexRootSize, &NewIndexRoot, &RootLength);
        DestroyBTree(Tree);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

        Status = AddIndexRoot(Vcb, FileRecord, NextAttr, NewIndexRoot, RootLength, L"$I30", 4);
        ExFreePoolWithTag(NewIndexRoot, TAG_NTFS);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
    }

    Status = AddNewMftEntry(FileRecord, Vcb, &FileMftIndex, TRUE);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    ULONGLONG FileRef;
    if (FileMftIndex == NTFS_FILE_ROOT)
        FileRef = FileMftIndex + ((ULONGLONG)NTFS_FILE_ROOT << 48);
    else
        FileRef = FileMftIndex + ((ULONGLONG)FileRecord->SequenceNumber << 48);

    *OutMftIndex = FileMftIndex;

    Status = NtfsAddFilenameToDirectory(Vcb, ParentMftIndex, FileRef, FilenameAttr, FALSE);

    free(FileRecord);
    return Status;
}

static NTSTATUS write_file_data(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex,
                                const char *data, ULONG data_len)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_CONTEXT DataCtx;
    NTSTATUS Status;
    ULONG AttrOffset, Written;

    FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return STATUS_INSUFFICIENT_RESOURCES;

    fprintf(stderr, "write_file_data: MftIndex=%llu, MFTContext DataSize=%llu IsNonRes=%d MappingOff=%u\n",
            (unsigned long long)MftIndex,
            (unsigned long long)Vcb->MFTContext->pRecord->NonResident.DataSize,
            Vcb->MFTContext->pRecord->IsNonResident,
            Vcb->MFTContext->pRecord->NonResident.MappingPairsOffset);

    Status = ReadFileRecord(Vcb, MftIndex, FileRecord);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "write_file_data: ReadFileRecord failed 0x%x for index %llu\n", (unsigned)Status, (unsigned long long)MftIndex);
        free(FileRecord); return Status;
    }

    Status = FindAttribute(Vcb, FileRecord, AttributeData, L"", 0, &DataCtx, &AttrOffset);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    if (data_len > DataCtx->pRecord->Resident.ValueLength) {
        Status = InternalSetResidentAttributeLength(Vcb, DataCtx, FileRecord, AttrOffset, data_len);
        if (!NT_SUCCESS(Status)) {
            ReleaseAttributeContext(DataCtx);
            free(FileRecord);
            return Status;
        }
        ReleaseAttributeContext(DataCtx);
        Status = FindAttribute(Vcb, FileRecord, AttributeData, L"", 0, &DataCtx, &AttrOffset);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
    }

    Status = WriteAttribute(Vcb, DataCtx, 0, (PUCHAR)data, data_len, &Written, FileRecord);

    ReleaseAttributeContext(DataCtx);
    free(FileRecord);
    return Status;
}

static ULONG read_file_data(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex,
                            char *buf, ULONG buf_size)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_CONTEXT DataCtx;
    NTSTATUS Status;
    ULONG ReadLen;

    FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return 0;

    Status = ReadFileRecord(Vcb, MftIndex, FileRecord);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return 0; }

    Status = FindAttribute(Vcb, FileRecord, AttributeData, L"", 0, &DataCtx, NULL);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return 0; }

    ReadLen = DataCtx->pRecord->Resident.ValueLength;
    if (ReadLen > buf_size) ReadLen = buf_size;

    ReadAttribute(Vcb, DataCtx, 0, (PCHAR)buf, ReadLen);

    ReleaseAttributeContext(DataCtx);
    free(FileRecord);
    return ReadLen;
}

static ULONGLONG lookup_by_path(PDEVICE_EXTENSION Vcb, const char *path)
{
    /* Split path on backslash and do multi-level lookup */
    char pathcopy[256];
    strncpy(pathcopy, path, sizeof(pathcopy) - 1);
    pathcopy[sizeof(pathcopy) - 1] = '\0';

    ULONGLONG currentDir = NTFS_FILE_ROOT;
    char *saveptr = NULL;
    char *component = strtok_r(pathcopy, "\\", &saveptr);

    while (component) {
        WCHAR wcomp[256];
        int wlen;
        ascii_to_wchar(component, wcomp, &wlen);

        UNICODE_STRING searchName;
        searchName.Buffer = wcomp;
        searchName.Length = wlen * sizeof(WCHAR);
        searchName.MaximumLength = searchName.Length;

        ULONG firstEntry = 0;
        ULONGLONG foundMft = 0;
        NTSTATUS Status = NtfsFindMftRecord(Vcb, currentDir, &searchName, &firstEntry, FALSE, FALSE, &foundMft);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "lookup_by_path('%s'): component '%s' in dir %llu returned 0x%x\n",
                    path, component, (unsigned long long)currentDir, (unsigned)Status);
            return 0;
        }

        currentDir = foundMft;
        component = strtok_r(NULL, "\\", &saveptr);
    }

    fprintf(stderr, "lookup_by_path('%s'): found MFT %llu\n", path, (unsigned long long)currentDir);
    return currentDir;
}

static int do_format(const char *imgpath, int size_mb)
{
    g_disk_fd = open(imgpath, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (g_disk_fd < 0) { perror("open for format"); return -1; }

    off_t img_size = (off_t)size_mb * 1024 * 1024;
    if (ftruncate(g_disk_fd, img_size) < 0) {
        perror("ftruncate");
        close(g_disk_fd); g_disk_fd = -1;
        return -1;
    }

    MKNTFS_IO io = {
        .context = NULL,
        .write = img_write,
        .read = img_read,
        .flush = img_flush,
    };

    MKNTFS_PARAMS params = {
        .total_sectors = (ULONGLONG)(img_size / 512),
        .sector_size = 512,
        .cluster_size = 4096,
        .mft_record_size = 1024,
        .index_record_size = 4096,
        .label = NULL,
        .serial_number = 0,
        .hidden_sectors = 0,
        .quick_format = 1,
    };

    printf("=== Phase 1: Formatting %s (%d MB) ===\n", imgpath, size_mb);
    int ret = mkntfs_format(&io, &params);
    if (ret < 0) {
        fprintf(stderr, "mkntfs_format failed: %d\n", ret);
        close(g_disk_fd); g_disk_fd = -1;
        return -1;
    }

    fsync(g_disk_fd);
    return 0;
}

static int do_create_files_with_data(PDEVICE_EXTENSION Vcb)
{
    NTSTATUS Status;
    int failures = 0;

    printf("\n=== Phase 2: Creating files with real data ===\n");

    #define NUM_FILES 200
    int i;

    for (i = 0; i < NUM_FILES; i++) {
        char path[64];
        char content[256];
        snprintf(path, sizeof(path), "testfile_%03d.dat", i);
        snprintf(content, sizeof(content), "Hello from test file %03d! This is test data for NTFS driver verification.", i);

        WCHAR name[64];
        int wlen;
        ascii_to_wchar(path, name, &wlen);

        ULONGLONG MftIndex;
        Status = create_file_record(Vcb, NTFS_FILE_ROOT, name, wlen, FALSE, &MftIndex);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: create '%s' => 0x%x\n", path, (unsigned)Status);
            failures++;
            if (failures <= 3) {
                fprintf(stderr, "  DEBUG: create_file_record failed for '%s' with 0x%x\n", path, (unsigned)Status);
            }
            if (failures > 5) {
                fprintf(stderr, "Too many failures, stopping.\n");
                return failures;
            }
            continue;
        }

        Status = write_file_data(Vcb, MftIndex, content, (ULONG)strlen(content) + 1);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: write data '%s' MftIndex=%llu => 0x%x\n", path, (unsigned long long)MftIndex, (unsigned)Status);
            failures++;
            if (failures <= 3) {
                fprintf(stderr, "  DEBUG: write_file_data failed for '%s' MftIndex=%llu with 0x%x\n", path, (unsigned long long)MftIndex, (unsigned)Status);
            }
            continue;
        }

        if ((i + 1) % 10 == 0)
            printf("  Created %d/%d files with data...\n", i + 1, NUM_FILES);
    }

    if (failures == 0) {
        printf("  All %d files created with data successfully.\n", NUM_FILES);
    }

    return failures;
}

static int do_create_subdirs(PDEVICE_EXTENSION Vcb)
{
    NTSTATUS Status;
    int failures = 0;

    printf("\n=== Phase 3: Creating subdirectories ===\n");

    const char *dir_names[] = { "docs", "images", "config" };
    int num_dirs = 3;
    ULONGLONG dir_mft[3];
    int d;

    for (d = 0; d < num_dirs; d++) {
        WCHAR name[32];
        int wlen;
        ascii_to_wchar(dir_names[d], name, &wlen);

        Status = create_file_record(Vcb, NTFS_FILE_ROOT, name, wlen, TRUE, &dir_mft[d]);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: create dir '%s' => 0x%x\n", dir_names[d], (unsigned)Status);
            failures++;
            continue;
        }

        printf("  Created directory '%s' (MFT %llu)\n", dir_names[d], (unsigned long long)dir_mft[d]);
    }

    if (failures > 0) return failures;

    printf("\n=== Phase 3b: Creating files in subdirectories ===\n");

    int files_per_dir = 10;
    for (d = 0; d < num_dirs; d++) {
        int f;
        for (f = 0; f < files_per_dir; f++) {
            char path[128];
            char content[256];
            snprintf(path, sizeof(path), "file_%03d.txt", f);
            snprintf(content, sizeof(content), "File %d in directory '%s'. Content for testing NTFS nested file operations.", f, dir_names[d]);

            WCHAR name[64];
            int wlen;
            ascii_to_wchar(path, name, &wlen);

            ULONGLONG MftIndex;
            Status = create_file_record(Vcb, dir_mft[d], name, wlen, FALSE, &MftIndex);
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: create '%s/%s' => 0x%x\n", dir_names[d], path, (unsigned)Status);
                failures++;
                continue;
            }

            Status = write_file_data(Vcb, MftIndex, content, (ULONG)strlen(content) + 1);
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: write data '%s/%s' => 0x%x\n", dir_names[d], path, (unsigned)Status);
                failures++;
                continue;
            }
        }
        printf("  Created %d files in '%s'\n", files_per_dir, dir_names[d]);
    }

    return failures;
}

static int do_verify_data(PDEVICE_EXTENSION Vcb)
{
    int failures = 0;

    printf("\n=== Phase 4: Verifying file data readback ===\n");

    #define NUM_FILES 200
    int i;
    for (i = 0; i < NUM_FILES; i++) {
        char path[64];
        char expected[256];
        char actual[256];
        snprintf(path, sizeof(path), "testfile_%03d.dat", i);
        snprintf(expected, sizeof(expected), "Hello from test file %03d! This is test data for NTFS driver verification.", i);

        ULONGLONG foundMft = lookup_by_path(Vcb, path);
        if (!foundMft) {
            printf("  LOOKUP FAIL '%s'\n", path);
            failures++;
            continue;
        }

        ULONG read_len = read_file_data(Vcb, foundMft, actual, sizeof(actual));
        if (read_len != (ULONG)strlen(expected) + 1) {
            printf("  SIZE MISMATCH '%s': expected %zu, got %u\n", path, strlen(expected) + 1, read_len);
            failures++;
            continue;
        }

        if (memcmp(actual, expected, read_len) != 0) {
            printf("  DATA MISMATCH '%s'\n", path);
            failures++;
            continue;
        }

        if ((i + 1) % 10 == 0)
            printf("  Verified %d/%d root files...\n", i + 1, NUM_FILES);
    }

    if (failures == 0)
        printf("  All %d root files verified.\n", NUM_FILES);

    printf("\n=== Phase 4b: Verifying subdirectory file data ===\n");

    const char *dir_names[] = { "docs", "images", "config" };
    int num_dirs = 3;
    int files_per_dir = 10;
    int d, f;

    for (d = 0; d < num_dirs; d++) {
        for (f = 0; f < files_per_dir; f++) {
            char full_path[128];
            char expected[256];
            char actual[256];
            snprintf(full_path, sizeof(full_path), "%s\\file_%03d.txt", dir_names[d], f);
            snprintf(expected, sizeof(expected), "File %d in directory '%s'. Content for testing NTFS nested file operations.", f, dir_names[d]);

            ULONGLONG foundMft = lookup_by_path(Vcb, full_path);
            if (!foundMft) {
                printf("  LOOKUP FAIL '%s'\n", full_path);
                failures++;
                continue;
            }

            ULONG read_len = read_file_data(Vcb, foundMft, actual, sizeof(actual));
            if (read_len != (ULONG)strlen(expected) + 1) {
                printf("  SIZE MISMATCH '%s': expected %zu, got %u\n", full_path, strlen(expected) + 1, read_len);
                failures++;
                continue;
            }

            if (memcmp(actual, expected, read_len) != 0) {
                printf("  DATA MISMATCH '%s'\n", full_path);
                failures++;
                continue;
            }
        }
        printf("  Verified %d files in '%s'\n", files_per_dir, dir_names[d]);
    }

    return failures;
}

static int do_verify_dirs(PDEVICE_EXTENSION Vcb)
{
    NTSTATUS Status;
    int failures = 0;

    printf("\n=== Phase 5: Verifying directory structure ===\n");

    const char *dir_names[] = { "docs", "images", "config" };
    int num_dirs = 3;
    int d;

    for (d = 0; d < num_dirs; d++) {
        ULONGLONG dir_mft = lookup_by_path(Vcb, dir_names[d]);
        if (!dir_mft) {
            printf("  FAIL: lookup dir '%s'\n", dir_names[d]);
            failures++;
            continue;
        }

        PFILE_RECORD_HEADER DirRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
        Status = ReadFileRecord(Vcb, dir_mft, DirRecord);
        if (!NT_SUCCESS(Status)) {
            printf("  FAIL: read dir record '%s': 0x%x\n", dir_names[d], (unsigned)Status);
            failures++;
            continue;
        }

        PNTFS_ATTR_CONTEXT IdxCtx;
        Status = FindAttribute(Vcb, DirRecord, AttributeIndexRoot, L"$I30", 4, &IdxCtx, NULL);
        if (!NT_SUCCESS(Status)) {
            printf("  FAIL: dir '%s' missing $INDEX_ROOT:$I30: 0x%x\n", dir_names[d], (unsigned)Status);
            free(DirRecord);
            failures++;
            continue;
        }

        ULONG entry_count = IdxCtx->pRecord->Resident.ValueLength;
        ReleaseAttributeContext(IdxCtx);
        free(DirRecord);

        printf("  Directory '%s' verified (MFT %llu, index root size: %u bytes)\n",
               dir_names[d], (unsigned long long)dir_mft, entry_count);
    }

    return failures;
}

int main(int argc, char *argv[])
{
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_fmtcopy.img";
    int size_mb = 64;
    int ret;

    ret = do_format(imgpath, size_mb);
    if (ret < 0) return 1;

    DEVICE_EXTENSION Vcb;
    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    printf("\n=== Initializing NTFS driver (VCB + MFT) ===\n");
    NTSTATUS Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "InitVcb failed: 0x%x\n", (unsigned)Status);
        close(g_disk_fd);
        return 1;
    }
    printf("  BytesPerCluster=%u BytesPerFileRecord=%u BytesPerIndexRecord=%u\n",
           Vcb.NtfsInfo.BytesPerCluster, Vcb.NtfsInfo.BytesPerFileRecord,
           Vcb.NtfsInfo.BytesPerIndexRecord);

    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "SetupMft failed: 0x%x\n", (unsigned)Status);
        close(g_disk_fd);
        return 1;
    }
    printf("  MFT loaded. MftDataOffset=%u\n", Vcb.MftDataOffset);

    int create_failures = do_create_files_with_data(&Vcb);
    fprintf(stderr, "DEBUG: After create_files, failures=%d MFTContext DataSize=%llu AllocSize=%llu HighestVCN=%llu\n",
            create_failures,
            (unsigned long long)Vcb.MFTContext->pRecord->NonResident.DataSize,
            (unsigned long long)Vcb.MFTContext->pRecord->NonResident.AllocatedSize,
            (unsigned long long)Vcb.MFTContext->pRecord->NonResident.HighestVCN);

    /* Dump root directory $I30 index after file creation */
    {
        PFILE_RECORD_HEADER RootRecord = (PFILE_RECORD_HEADER)malloc(Vcb.NtfsInfo.BytesPerFileRecord);
        NTSTATUS s = ReadFileRecord(&Vcb, NTFS_FILE_ROOT, RootRecord);
        if (NT_SUCCESS(s)) {
            {
                PNTFS_ATTR_CONTEXT IdxCtx;
                s = FindAttribute(&Vcb, RootRecord, AttributeIndexRoot, L"$I30", 4, &IdxCtx, NULL);
                if (NT_SUCCESS(s)) {
                    PINDEX_ROOT_ATTRIBUTE ira = (PINDEX_ROOT_ATTRIBUTE)((ULONG_PTR)IdxCtx->pRecord + IdxCtx->pRecord->Resident.ValueOffset);
                    fprintf(stderr, "Root $INDEX_ROOT:$I30: size=%u flags=%u EntriesOffset=%u TotalSize=%u AllocSize=%u\n",
                            IdxCtx->pRecord->Resident.ValueLength,
                            ira->Header.Flags,
                            ira->Header.FirstEntryOffset,
                            ira->Header.TotalSizeOfEntries,
                            ira->Header.AllocatedSize);
                    ReleaseAttributeContext(IdxCtx);
                }
                s = FindAttribute(&Vcb, RootRecord, AttributeIndexAllocation, L"$I30", 4, &IdxCtx, NULL);
                if (NT_SUCCESS(s)) {
                    fprintf(stderr, "Root $INDEX_ALLOCATION:$I30: non-resident=%d DataSize=%llu AllocSize=%llu HighestVCN=%llu\n",
                            IdxCtx->pRecord->IsNonResident,
                            (unsigned long long)IdxCtx->pRecord->NonResident.DataSize,
                            (unsigned long long)IdxCtx->pRecord->NonResident.AllocatedSize,
                            (unsigned long long)IdxCtx->pRecord->NonResident.HighestVCN);
                    ReleaseAttributeContext(IdxCtx);
                } else {
                    fprintf(stderr, "Root has NO $INDEX_ALLOCATION:$I30\n");
                }
            }
        }
        free(RootRecord);
    }

    int subdir_failures = do_create_subdirs(&Vcb);
    int verify_failures = do_verify_data(&Vcb);
    int dir_failures = do_verify_dirs(&Vcb);

    close(g_disk_fd);
    g_disk_fd = -1;

    printf("\n=== Summary ===\n");
    printf("  Image: %s\n", imgpath);
    printf("  Root files: %d/%d passed\n", NUM_FILES - create_failures, NUM_FILES);
    printf("  Subdirs: %d/%d dirs + %d files passed\n", 3 - subdir_failures, 3, 30);
    printf("  Data readback: %d/%d files verified\n", NUM_FILES + 30 - verify_failures, NUM_FILES + 30);
    printf("  Dir structure: %d/%d dirs verified\n", 3 - dir_failures, 3);

    int total_failures = create_failures + subdir_failures + verify_failures + dir_failures;
    if (total_failures == 0) {
        printf("  RESULT: ALL PASS\n");
        return 0;
    } else {
        printf("  RESULT: %d FAILURES\n", total_failures);
        return 1;
    }
}
