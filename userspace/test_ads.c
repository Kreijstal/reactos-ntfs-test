/*
 * Alternate-data-stream (ADS) tests for the ReactOS NTFS driver.
 *
 * 1. Unit-tests NtfsParseStreamPath (fcb.c): stream-suffix splitting,
 *    ":$DATA" normalization and invalid-syntax rejection.
 * 2. Formats an image with mkntfs, creates a base file with unnamed $DATA
 *    content, then exercises the attribute machinery: AddDataStream
 *    (sorted insert + collision), case-insensitive FindAttribute lookup,
 *    per-stream data independence, stream enumeration (the walk backing
 *    FileStreamInformation), resident->non-resident growth of a named
 *    stream, and NtfsDeleteStream (resident and non-resident victims).
 * 3. Drives the FCB layer the same way the create path does
 *    (NtfsParseStreamPath + NtfsGetFCBForFile): open-by-name of
 *    "file:stream", case-insensitive stream FCB reuse, missing-stream and
 *    invalid-name statuses, and the directory-ADS rejection.
 *
 * Usage: ./test_ads [image.img]   (default /tmp/test_ads.img, 64MB)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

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
static int g_failures = 0;

#define CHECK(cond, ...)                                            \
    do {                                                            \
        if (cond) {                                                 \
            printf("  PASS: " __VA_ARGS__);                         \
            printf("\n");                                           \
        } else {                                                    \
            printf("  FAIL: " __VA_ARGS__);                         \
            printf("\n");                                           \
            g_failures++;                                           \
        }                                                           \
    } while (0)

/* ---- disk plumbing (same shape as test_format_copy.c) ---- */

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

/* Real implementation (mirrors dirctl.c) - the FCB layer initializes stream
 * FCB sizes through this, which is exactly what the test verifies. */
ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION DeviceExt, PFILE_RECORD_HEADER FileRecord,
                          PCWSTR Stream, ULONG StreamLength, PULONGLONG AllocatedSize)
{
    ULONGLONG Size = 0ULL;
    ULONGLONG Allocated = 0ULL;
    NTSTATUS Status;
    PNTFS_ATTR_CONTEXT DataContext;

    Status = FindAttribute(DeviceExt, FileRecord, AttributeData, Stream, StreamLength, &DataContext, NULL);
    if (NT_SUCCESS(Status))
    {
        Size = AttributeDataLength(DataContext->pRecord);
        Allocated = AttributeAllocatedLength(DataContext->pRecord);
        ReleaseAttributeContext(DataContext);
    }

    if (AllocatedSize != NULL) *AllocatedSize = Allocated;
    return Size;
}

ULONGLONG NtfsGetFreeClusters(PDEVICE_EXTENSION DeviceExt) { (void)DeviceExt; return 10000; }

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
    static NTFS_FCB VolumeFcb;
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

    memset(&VolumeFcb, 0, sizeof(NTFS_FCB));
    VolumeFcb.MFTIndex = NTFS_FILE_MFT;
    Vcb->VolumeFcb = (struct _FCB *)&VolumeFcb;

    return STATUS_SUCCESS;
}

static void ascii_to_wchar(const char *ascii, WCHAR *out, int *out_len)
{
    int i;
    for (i = 0; ascii[i]; i++)
        out[i] = (WCHAR)(unsigned char)ascii[i];
    out[i] = 0;
    if (out_len) *out_len = i;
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

/* Write into the given $DATA stream of a record (Stream = L"" for unnamed). */
static NTSTATUS write_stream_data(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex,
                                  const WCHAR *Stream,
                                  const char *data, ULONG data_len)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_CONTEXT DataCtx;
    NTSTATUS Status;
    ULONG AttrOffset, Written;
    ULONG StreamLen = (ULONG)wcslen(Stream);

    FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return STATUS_INSUFFICIENT_RESOURCES;

    Status = ReadFileRecord(Vcb, MftIndex, FileRecord);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    Status = FindAttribute(Vcb, FileRecord, AttributeData, Stream, StreamLen, &DataCtx, &AttrOffset);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    if (!DataCtx->pRecord->IsNonResident &&
        data_len > DataCtx->pRecord->Resident.ValueLength) {
        Status = InternalSetResidentAttributeLength(Vcb, DataCtx, FileRecord, AttrOffset, data_len);
        ReleaseAttributeContext(DataCtx);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
        Status = FindAttribute(Vcb, FileRecord, AttributeData, Stream, StreamLen, &DataCtx, &AttrOffset);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
    }

    Status = WriteAttribute(Vcb, DataCtx, 0, (PUCHAR)data, data_len, &Written, FileRecord);

    ReleaseAttributeContext(DataCtx);
    free(FileRecord);
    return Status;
}

/* Read back a $DATA stream by name; returns bytes read (0 on failure). */
static ULONG read_stream_data(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex,
                              const WCHAR *Stream, char *buf, ULONG buf_size)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_CONTEXT DataCtx;
    NTSTATUS Status;
    ULONG ReadLen;

    FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return 0;

    Status = ReadFileRecord(Vcb, MftIndex, FileRecord);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return 0; }

    Status = FindAttribute(Vcb, FileRecord, AttributeData, Stream, wcslen(Stream), &DataCtx, NULL);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return 0; }

    ReadLen = (ULONG)AttributeDataLength(DataCtx->pRecord);
    if (ReadLen > buf_size) ReadLen = buf_size;

    ReadAttribute(Vcb, DataCtx, 0, (PCHAR)buf, ReadLen);

    ReleaseAttributeContext(DataCtx);
    free(FileRecord);
    return ReadLen;
}

/* Enumerate the names of all $DATA attributes of a record - the same walk
 * NtfsGetStreamInformation (FileStreamInformation) performs.  Names are
 * returned "!"-joined in enumeration (= on-disk) order; the unnamed stream
 * is reported as "<default>". */
static int enum_streams(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex,
                        char *out, size_t out_size)
{
    PFILE_RECORD_HEADER FileRecord;
    FIND_ATTR_CONTXT Context;
    PNTFS_ATTR_RECORD Attribute;
    NTSTATUS Status;
    int count = 0;
    size_t used = 0;

    out[0] = '\0';

    FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return -1;

    Status = ReadFileRecord(Vcb, MftIndex, FileRecord);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return -1; }

    Status = FindFirstAttribute(&Context, Vcb, FileRecord, FALSE, &Attribute);
    while (NT_SUCCESS(Status))
    {
        if (Attribute->Type == AttributeData)
        {
            char name[300];
            int i;

            if (Attribute->NameLength == 0)
            {
                snprintf(name, sizeof(name), "<default>");
            }
            else
            {
                PWCHAR wname = (PWCHAR)((ULONG_PTR)Attribute + Attribute->NameOffset);
                for (i = 0; i < Attribute->NameLength && i < 299; i++)
                    name[i] = (char)wname[i];
                name[i] = '\0';
            }

            used += snprintf(out + used, out_size - used, "%s%s", count ? "!" : "", name);
            count++;
        }

        Status = FindNextAttribute(&Context, &Attribute);
    }
    FindCloseAttribute(&Context);
    free(FileRecord);
    return count;
}

/* ---- parser unit tests ---- */

static void check_parse(const char *input, NTSTATUS expected_status,
                        const char *expected_name, const char *expected_stream,
                        NTFS_STREAM_TYPE expected_type)
{
    WCHAR buf[600];
    WCHAR wexp_name[600];
    WCHAR wexp_stream[600];
    UNICODE_STRING Name, Stream;
    NTFS_STREAM_TYPE Type;
    NTSTATUS Status;
    int len;

    ascii_to_wchar(input, buf, &len);
    Name.Buffer = buf;
    Name.Length = (USHORT)(len * sizeof(WCHAR));
    Name.MaximumLength = Name.Length + sizeof(WCHAR);

    Status = NtfsParseStreamPath(&Name, &Stream, &Type);

    if (Status != expected_status)
    {
        printf("  FAIL: parse '%s': status 0x%x != expected 0x%x\n",
               input, (unsigned)Status, (unsigned)expected_status);
        g_failures++;
        return;
    }

    if (NT_SUCCESS(expected_status) && Type != expected_type)
    {
        printf("  FAIL: parse '%s': stream type %d != expected %d\n",
               input, (int)Type, (int)expected_type);
        g_failures++;
        return;
    }

    if (NT_SUCCESS(expected_status))
    {
        ascii_to_wchar(expected_name, wexp_name, NULL);
        ascii_to_wchar(expected_stream ? expected_stream : "", wexp_stream, NULL);

        if (Name.Length != wcslen(wexp_name) * sizeof(WCHAR) ||
            memcmp(Name.Buffer, wexp_name, Name.Length) != 0 ||
            Name.Buffer[Name.Length / sizeof(WCHAR)] != 0)
        {
            printf("  FAIL: parse '%s': normalized name mismatch (len=%u)\n",
                   input, Name.Length);
            g_failures++;
            return;
        }

        if (Stream.Length != wcslen(wexp_stream) * sizeof(WCHAR) ||
            (Stream.Length != 0 && memcmp(Stream.Buffer, wexp_stream, Stream.Length) != 0))
        {
            printf("  FAIL: parse '%s': stream mismatch (len=%u)\n",
                   input, Stream.Length);
            g_failures++;
            return;
        }
    }

    printf("  PASS: parse '%s'\n", input);
}

#ifndef STATUS_OBJECT_NAME_INVALID
#define STATUS_OBJECT_NAME_INVALID ((NTSTATUS)0xC0000033L)
#endif
#ifndef STATUS_FILE_IS_A_DIRECTORY
#define STATUS_FILE_IS_A_DIRECTORY ((NTSTATUS)0xC00000BAL)
#endif
#ifndef STATUS_NOT_A_DIRECTORY
#define STATUS_NOT_A_DIRECTORY ((NTSTATUS)0xC0000103L)
#endif

static void test_parser(void)
{
    char longname[300];
    int i;

    printf("\n=== Phase 1: NtfsParseStreamPath unit tests ===\n");

    check_parse("\\dir\\file.txt", STATUS_SUCCESS, "\\dir\\file.txt", NULL, NtfsStreamTypeData);
    check_parse("\\dir\\file.txt:Str", STATUS_SUCCESS, "\\dir\\file.txt:Str", "Str", NtfsStreamTypeData);
    check_parse("\\dir\\file.txt:Str:$DATA", STATUS_SUCCESS, "\\dir\\file.txt:Str", "Str", NtfsStreamTypeData);
    check_parse("\\dir\\file.txt:Str:$data", STATUS_SUCCESS, "\\dir\\file.txt:Str", "Str", NtfsStreamTypeData);
    check_parse("\\dir\\file.txt::$DATA", STATUS_SUCCESS, "\\dir\\file.txt", NULL, NtfsStreamTypeDefaultData);
    check_parse("\\dir\\file.txt::$data", STATUS_SUCCESS, "\\dir\\file.txt", NULL, NtfsStreamTypeDefaultData);
    check_parse("file:x:$DATA", STATUS_SUCCESS, "file:x", "x", NtfsStreamTypeData);
    check_parse("relative\\file:x", STATUS_SUCCESS, "relative\\file:x", "x", NtfsStreamTypeData);

    /* $INDEX_ALLOCATION - the directory stream.  Both spellings (empty
     * name and $I30) normalize to the plain path, case-insensitively. */
    check_parse("\\d\\sub::$INDEX_ALLOCATION", STATUS_SUCCESS, "\\d\\sub", NULL, NtfsStreamTypeIndexAllocation);
    check_parse("sub:$I30:$INDEX_ALLOCATION", STATUS_SUCCESS, "sub", NULL, NtfsStreamTypeIndexAllocation);
    check_parse("sub:$i30:$index_allocation", STATUS_SUCCESS, "sub", NULL, NtfsStreamTypeIndexAllocation);
    check_parse("sub::$index_allocation", STATUS_SUCCESS, "sub", NULL, NtfsStreamTypeIndexAllocation);
    /* ...but only those two names; anything else is invalid. */
    check_parse("sub:s:$INDEX_ALLOCATION", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("sub:$I3:$INDEX_ALLOCATION", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("sub:$I300:$INDEX_ALLOCATION", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    /* "$I30" without a type suffix is just a named $DATA stream. */
    check_parse("file:$I30", STATUS_SUCCESS, "file:$I30", "$I30", NtfsStreamTypeData);
    check_parse("file:$I30:$DATA", STATUS_SUCCESS, "file:$I30", "$I30", NtfsStreamTypeData);

    check_parse("file:", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file::", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file:a:b", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file:a:b:c", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("di:r\\file", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file:st*r", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file:st?r", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);

    /* Every other $TYPE is not openable ([MS-FSCC] 2.1.5). */
    check_parse("file::$BITMAP", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file:s:$BITMAP", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file::$EA", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file::$ATTRIBUTE_LIST", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file::$REPARSE_POINT", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file::$LOGGED_UTILITY_STREAM", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file::$JUNK", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
    check_parse("file::$DATA2", STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);

    /* 255-char stream name is legal, 256 is not. */
    memset(longname, 0, sizeof(longname));
    strcpy(longname, "f:");
    for (i = 0; i < 255; i++) longname[2 + i] = 'a';
    check_parse(longname, STATUS_SUCCESS, longname, longname + 2, NtfsStreamTypeData);
    longname[2 + 255] = 'a';
    longname[2 + 256] = '\0';
    check_parse(longname, STATUS_OBJECT_NAME_INVALID, NULL, NULL, NtfsStreamTypeData);
}

/* ---- main ---- */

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

    MKNTFS_IO io = { NULL, img_write, img_read, img_flush };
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

    printf("=== Phase 0: Formatting %s (%d MB) ===\n", imgpath, size_mb);
    if (mkntfs_format(&io, &params) < 0) {
        fprintf(stderr, "mkntfs_format failed\n");
        close(g_disk_fd); g_disk_fd = -1;
        return -1;
    }

    fsync(g_disk_fd);
    return 0;
}

int main(int argc, char *argv[])
{
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_ads.img";
    NTSTATUS Status;
    ULONGLONG FileMft = 0, DirMft = 0;
    WCHAR wname[64];
    int wlen;
    char buf[8192];
    char streams[1024];
    int nstreams;

    static const char default_data[] = "default stream content of ads.txt";
    static const char stream_data[]  = "named stream payload - independent!";
    static const char zeta_data[]    = "zeta stream";

    /* Parser tests don't need the volume. */
    test_parser();

    if (do_format(imgpath, 64) < 0)
        return 1;

    DEVICE_EXTENSION Vcb;
    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    Vcb.Identifier.Type = NTFS_TYPE_VCB;
    Vcb.Identifier.Size = sizeof(DEVICE_EXTENSION);
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->FcbLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_FCB), 0, 0);
    InitializeListHead(&NtfsGlobalData->ZombieFcbList);
    KeInitializeSpinLock(&NtfsGlobalData->ZombieLock);
    InitializeListHead(&Vcb.FcbListHead);
    KeInitializeSpinLock(&Vcb.FcbListLock);

    printf("\n=== Initializing NTFS driver (VCB + MFT) ===\n");
    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "InitVcb failed 0x%x\n", (unsigned)Status); return 1; }
    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "SetupMft failed 0x%x\n", (unsigned)Status); return 1; }

    /* ---- Phase 2: base file with default-stream data ---- */
    printf("\n=== Phase 2: base file + unnamed $DATA ===\n");

    ascii_to_wchar("ads.txt", wname, &wlen);
    Status = create_file_record(&Vcb, NTFS_FILE_ROOT, wname, wlen, FALSE, &FileMft);
    CHECK(NT_SUCCESS(Status), "create base file ads.txt (0x%x, MFT %llu)",
          (unsigned)Status, (unsigned long long)FileMft);

    Status = write_stream_data(&Vcb, FileMft, L"", default_data, sizeof(default_data));
    CHECK(NT_SUCCESS(Status), "write unnamed $DATA (0x%x)", (unsigned)Status);

    ascii_to_wchar("subdir", wname, &wlen);
    Status = create_file_record(&Vcb, NTFS_FILE_ROOT, wname, wlen, TRUE, &DirMft);
    CHECK(NT_SUCCESS(Status), "create subdir (0x%x, MFT %llu)",
          (unsigned)Status, (unsigned long long)DirMft);

    /* ---- Phase 3: create named streams via AddDataStream ---- */
    printf("\n=== Phase 3: AddDataStream (create, collision, ordering) ===\n");
    {
        PFILE_RECORD_HEADER FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb.NtfsInfo.BytesPerFileRecord);
        PNTFS_ATTR_CONTEXT Ctx;

        Status = ReadFileRecord(&Vcb, FileMft, FileRecord);
        CHECK(NT_SUCCESS(Status), "read base record (0x%x)", (unsigned)Status);

        Status = AddDataStream(&Vcb, FileRecord, L"Stream", 6);
        CHECK(NT_SUCCESS(Status), "AddDataStream 'Stream' (0x%x)", (unsigned)Status);

        Status = AddDataStream(&Vcb, FileRecord, L"zeta", 4);
        CHECK(NT_SUCCESS(Status), "AddDataStream 'zeta' (0x%x)", (unsigned)Status);

        Status = AddDataStream(&Vcb, FileRecord, L"Alpha", 5);
        CHECK(NT_SUCCESS(Status), "AddDataStream 'Alpha' (0x%x)", (unsigned)Status);

        /* Case-insensitive duplicate must collide. */
        Status = AddDataStream(&Vcb, FileRecord, L"ALPHA", 5);
        CHECK(Status == STATUS_OBJECT_NAME_COLLISION,
              "duplicate 'ALPHA' -> STATUS_OBJECT_NAME_COLLISION (0x%x)", (unsigned)Status);

        Status = UpdateFileRecord(&Vcb, FileMft, FileRecord);
        CHECK(NT_SUCCESS(Status), "UpdateFileRecord (0x%x)", (unsigned)Status);
        free(FileRecord);

        /* Case-insensitive lookup, case-preserving storage. */
        FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb.NtfsInfo.BytesPerFileRecord);
        Status = ReadFileRecord(&Vcb, FileMft, FileRecord);
        CHECK(NT_SUCCESS(Status), "re-read record from disk (0x%x)", (unsigned)Status);

        Status = FindAttribute(&Vcb, FileRecord, AttributeData, L"Stream", 6, &Ctx, NULL);
        CHECK(NT_SUCCESS(Status), "FindAttribute 'Stream' exact case (0x%x)", (unsigned)Status);
        if (NT_SUCCESS(Status)) ReleaseAttributeContext(Ctx);

        Status = FindAttribute(&Vcb, FileRecord, AttributeData, L"sTrEaM", 6, &Ctx, NULL);
        CHECK(NT_SUCCESS(Status), "FindAttribute 'sTrEaM' case-insensitive (0x%x)", (unsigned)Status);
        if (NT_SUCCESS(Status)) {
            PWCHAR n = (PWCHAR)((ULONG_PTR)Ctx->pRecord + Ctx->pRecord->NameOffset);
            CHECK(memcmp(n, L"Stream", 6 * sizeof(WCHAR)) == 0,
                  "stored name is case-preserved 'Stream'");
            ReleaseAttributeContext(Ctx);
        }

        Status = FindAttribute(&Vcb, FileRecord, AttributeData, L"missing", 7, &Ctx, NULL);
        CHECK(Status == STATUS_OBJECT_NAME_NOT_FOUND,
              "FindAttribute 'missing' -> STATUS_OBJECT_NAME_NOT_FOUND (0x%x)", (unsigned)Status);

        free(FileRecord);
    }

    /* On-disk enumeration order must be: unnamed, then names case-insensitively
     * sorted (Alpha < Stream < zeta) - the order FileStreamInformation reports. */
    nstreams = enum_streams(&Vcb, FileMft, streams, sizeof(streams));
    CHECK(nstreams == 4 && strcmp(streams, "<default>!Alpha!Stream!zeta") == 0,
          "stream enumeration/order '%s' (n=%d)", streams, nstreams);

    /* ---- Phase 4: per-stream data independence ---- */
    printf("\n=== Phase 4: read/write independence ===\n");

    Status = write_stream_data(&Vcb, FileMft, L"Stream", stream_data, sizeof(stream_data));
    CHECK(NT_SUCCESS(Status), "write named stream 'Stream' (0x%x)", (unsigned)Status);

    Status = write_stream_data(&Vcb, FileMft, L"zeta", zeta_data, sizeof(zeta_data));
    CHECK(NT_SUCCESS(Status), "write named stream 'zeta' (0x%x)", (unsigned)Status);

    memset(buf, 0, sizeof(buf));
    CHECK(read_stream_data(&Vcb, FileMft, L"", buf, sizeof(buf)) == sizeof(default_data) &&
          memcmp(buf, default_data, sizeof(default_data)) == 0,
          "unnamed stream data intact after named-stream writes");

    memset(buf, 0, sizeof(buf));
    CHECK(read_stream_data(&Vcb, FileMft, L"Stream", buf, sizeof(buf)) == sizeof(stream_data) &&
          memcmp(buf, stream_data, sizeof(stream_data)) == 0,
          "named stream 'Stream' data reads back");

    memset(buf, 0, sizeof(buf));
    CHECK(read_stream_data(&Vcb, FileMft, L"STREAM", buf, sizeof(buf)) == sizeof(stream_data) &&
          memcmp(buf, stream_data, sizeof(stream_data)) == 0,
          "named stream read via different case 'STREAM'");

    memset(buf, 0, sizeof(buf));
    CHECK(read_stream_data(&Vcb, FileMft, L"zeta", buf, sizeof(buf)) == sizeof(zeta_data) &&
          memcmp(buf, zeta_data, sizeof(zeta_data)) == 0,
          "named stream 'zeta' data reads back");

    /* ---- Phase 5: resident -> non-resident growth of a named stream ---- */
    printf("\n=== Phase 5: named stream growth to non-resident ===\n");
    {
        PFILE_RECORD_HEADER FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb.NtfsInfo.BytesPerFileRecord);
        PNTFS_ATTR_CONTEXT Ctx;
        ULONG AttrOffset;
        LARGE_INTEGER BigSize;
        ULONG Written;
        char *big = malloc(4096);
        int i;

        for (i = 0; i < 4096; i++) big[i] = (char)('A' + (i % 23));

        Status = ReadFileRecord(&Vcb, FileMft, FileRecord);
        if (NT_SUCCESS(Status))
            Status = AddDataStream(&Vcb, FileRecord, L"Big", 3);
        if (NT_SUCCESS(Status))
            Status = UpdateFileRecord(&Vcb, FileMft, FileRecord);
        CHECK(NT_SUCCESS(Status), "AddDataStream 'Big' (0x%x)", (unsigned)Status);

        Status = FindAttribute(&Vcb, FileRecord, AttributeData, L"Big", 3, &Ctx, &AttrOffset);
        CHECK(NT_SUCCESS(Status), "find 'Big' (0x%x)", (unsigned)Status);

        BigSize.QuadPart = 4096;
        Status = SetResidentAttributeDataLength(&Vcb, Ctx, AttrOffset, FileRecord, &BigSize);
        CHECK(NT_SUCCESS(Status) && Ctx->pRecord->IsNonResident,
              "grow 'Big' to 4096 -> non-resident (0x%x, nr=%u)",
              (unsigned)Status, Ctx->pRecord->IsNonResident);

        Status = UpdateFileRecord(&Vcb, FileMft, FileRecord);
        CHECK(NT_SUCCESS(Status), "persist grown record (0x%x)", (unsigned)Status);

        Status = WriteAttribute(&Vcb, Ctx, 0, (PUCHAR)big, 4096, &Written, FileRecord);
        CHECK(NT_SUCCESS(Status) && Written == 4096,
              "write 4096 bytes to non-resident 'Big' (0x%x, %lu)", (unsigned)Status, (unsigned long)Written);
        ReleaseAttributeContext(Ctx);
        free(FileRecord);

        /* Name must survive the conversion: fresh lookup from disk. */
        memset(buf, 0, sizeof(buf));
        CHECK(read_stream_data(&Vcb, FileMft, L"BIG", buf, sizeof(buf)) == 4096 &&
              memcmp(buf, big, 4096) == 0,
              "non-resident named stream reads back by name (case-insensitive)");

        /* Default stream still intact. */
        memset(buf, 0, sizeof(buf));
        CHECK(read_stream_data(&Vcb, FileMft, L"", buf, sizeof(buf)) == sizeof(default_data) &&
              memcmp(buf, default_data, sizeof(default_data)) == 0,
              "unnamed stream data intact after conversion");

        free(big);
    }

    /* ---- Phase 6: FCB-level open-by-name (the create-path sequence) ---- */
    printf("\n=== Phase 6: FCB open-by-name ===\n");
    {
        /* Mirror NtfsCreateFile: parse/normalize first, then resolve. */
        struct {
            const char *path;
            NTSTATUS expect;
            const char *expect_stream;  /* NULL = default */
            ULONGLONG expect_size;
        } cases[] = {
            { "\\ads.txt",                STATUS_SUCCESS, NULL,     sizeof(default_data) },
            { "\\ads.txt::$DATA",         STATUS_SUCCESS, NULL,     sizeof(default_data) },
            { "\\ads.txt:Stream",         STATUS_SUCCESS, "Stream", sizeof(stream_data) },
            { "\\ads.txt:Stream:$DATA",   STATUS_SUCCESS, "Stream", sizeof(stream_data) },
            { "\\ads.txt:missing",        STATUS_OBJECT_NAME_NOT_FOUND, NULL, 0 },
            { "\\ads.txt:a:b:c",          STATUS_OBJECT_NAME_INVALID, NULL, 0 },
            { "\\ads.txt:Stream:$BAD",    STATUS_OBJECT_NAME_INVALID, NULL, 0 },
            { "\\subdir:Stream",          STATUS_OBJECT_NAME_INVALID, NULL, 0 },
            { "\\subdir",                 STATUS_SUCCESS, NULL,     0 },
            /* Typed opens: the directory stream opens the directory, both
             * spellings, any case; a file target is not a directory; the
             * explicit default $DATA stream of a directory doesn't exist. */
            { "\\subdir::$INDEX_ALLOCATION",      STATUS_SUCCESS, NULL, 0 },
            { "\\subdir:$I30:$INDEX_ALLOCATION",  STATUS_SUCCESS, NULL, 0 },
            { "\\subdir:$i30:$index_allocation",  STATUS_SUCCESS, NULL, 0 },
            { "\\subdir:x:$INDEX_ALLOCATION",     STATUS_OBJECT_NAME_INVALID, NULL, 0 },
            { "\\ads.txt::$INDEX_ALLOCATION",     STATUS_NOT_A_DIRECTORY, NULL, 0 },
            { "\\subdir::$DATA",                  STATUS_FILE_IS_A_DIRECTORY, NULL, 0 },
        };
        unsigned c;
        PNTFS_FCB FirstStreamFcb = NULL;
        PNTFS_FCB PlainFcb = NULL;

        for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++)
        {
            WCHAR pbuf[600];
            UNICODE_STRING Name, StreamPart;
            NTFS_STREAM_TYPE StreamKind;
            PNTFS_FCB Fcb = NULL, ParentFcb = NULL;
            int plen;

            ascii_to_wchar(cases[c].path, pbuf, &plen);
            Name.Buffer = pbuf;
            Name.Length = (USHORT)(plen * sizeof(WCHAR));
            Name.MaximumLength = Name.Length + sizeof(WCHAR);

            Status = NtfsParseStreamPath(&Name, &StreamPart, &StreamKind);
            if (NT_SUCCESS(Status))
            {
                Status = NtfsGetFCBForFile(&Vcb, &ParentFcb, &Fcb, pbuf, FALSE);
                if (ParentFcb) NtfsReleaseFCB(&Vcb, ParentFcb);
            }

            /* Mirror NtfsCreateFile's post-open typed-stream routing:
             * $INDEX_ALLOCATION demands a directory, an explicit "::$DATA"
             * a non-directory. */
            if (NT_SUCCESS(Status) && Fcb != NULL)
            {
                if (StreamKind == NtfsStreamTypeIndexAllocation &&
                    !NtfsFCBIsDirectory(Fcb))
                {
                    NtfsReleaseFCB(&Vcb, Fcb);
                    Fcb = NULL;
                    Status = STATUS_NOT_A_DIRECTORY;
                }
                else if (StreamKind == NtfsStreamTypeDefaultData &&
                         NtfsFCBIsDirectory(Fcb))
                {
                    NtfsReleaseFCB(&Vcb, Fcb);
                    Fcb = NULL;
                    Status = STATUS_FILE_IS_A_DIRECTORY;
                }
            }

            if (Status != cases[c].expect)
            {
                printf("  FAIL: open '%s': 0x%x != expected 0x%x\n",
                       cases[c].path, (unsigned)Status, (unsigned)cases[c].expect);
                g_failures++;
            }
            else if (NT_SUCCESS(Status) && Fcb != NULL)
            {
                WCHAR wstream[300];
                ascii_to_wchar(cases[c].expect_stream ? cases[c].expect_stream : "", wstream, NULL);

                if (wcscmp(Fcb->Stream, wstream) != 0)
                {
                    printf("  FAIL: open '%s': FCB stream mismatch\n", cases[c].path);
                    g_failures++;
                }
                else if (!NtfsFCBIsDirectory(Fcb) &&
                         (ULONGLONG)Fcb->RFCB.FileSize.QuadPart != cases[c].expect_size)
                {
                    printf("  FAIL: open '%s': size %llu != expected %llu\n",
                           cases[c].path,
                           (unsigned long long)Fcb->RFCB.FileSize.QuadPart,
                           (unsigned long long)cases[c].expect_size);
                    g_failures++;
                }
                else
                {
                    printf("  PASS: open '%s' (stream='%s', size=%llu)\n",
                           cases[c].path,
                           cases[c].expect_stream ? cases[c].expect_stream : "<default>",
                           (unsigned long long)Fcb->RFCB.FileSize.QuadPart);
                }

                if (c == 0)
                {
                    /* keep the plain "\ads.txt" FCB referenced */
                    PlainFcb = Fcb;
                    Fcb = NULL;
                }
                else if (c == 2)
                {
                    /* keep the first "\ads.txt:Stream" FCB referenced */
                    FirstStreamFcb = Fcb;
                    Fcb = NULL;
                }
            }
            else
            {
                printf("  PASS: open '%s' -> 0x%x\n", cases[c].path, (unsigned)Status);
            }

            if (Fcb) NtfsReleaseFCB(&Vcb, Fcb);
        }

        /* Case-insensitive FCB table hit: a different-case reopen must land
         * on the very same FCB (per-stream FCB keyed by PathName+stream). */
        {
            PNTFS_FCB Fcb2 = NtfsGrabFCBFromTable(&Vcb, L"\\ads.txt:sTREAM");
            CHECK(Fcb2 != NULL && Fcb2 == FirstStreamFcb,
                  "case-insensitive reopen shares the stream FCB");
            if (Fcb2) NtfsReleaseFCB(&Vcb, Fcb2);
        }

        /* Plain file FCB and stream FCB must be distinct objects with
         * independent sizes (per-stream FCBs). */
        CHECK(PlainFcb != NULL && FirstStreamFcb != NULL && PlainFcb != FirstStreamFcb,
              "default-stream FCB distinct from named-stream FCB");
        CHECK(PlainFcb != NULL && FirstStreamFcb != NULL &&
              PlainFcb->RFCB.FileSize.QuadPart != FirstStreamFcb->RFCB.FileSize.QuadPart,
              "per-stream FCB sizes are independent");

        if (PlainFcb) NtfsReleaseFCB(&Vcb, PlainFcb);
        if (FirstStreamFcb) NtfsReleaseFCB(&Vcb, FirstStreamFcb);
    }

    /* ---- Phase 6b: typed directory opens ---- */
    printf("\n=== Phase 6b: typed $INDEX_ALLOCATION / default-$DATA opens ===\n");
    {
        WCHAR tbuf[64];
        UNICODE_STRING TName, TStream;
        NTFS_STREAM_TYPE TKind;
        PNTFS_FCB DirFcb = NULL, TypedFcb = NULL, ParentFcb = NULL;
        NTSTATUS Status2;
        int tlen;

        /* The create path normalizes the name before the walk, so a typed
         * directory open must land on the very same FCB as a plain open. */
        Status = NtfsGetFCBForFile(&Vcb, &ParentFcb, &DirFcb, L"\\subdir", FALSE);
        if (ParentFcb) { NtfsReleaseFCB(&Vcb, ParentFcb); ParentFcb = NULL; }
        CHECK(NT_SUCCESS(Status) && DirFcb != NULL && NtfsFCBIsDirectory(DirFcb),
              "plain open of \\subdir (0x%x)", (unsigned)Status);

        ascii_to_wchar("\\subdir:$I30:$INDEX_ALLOCATION", tbuf, &tlen);
        TName.Buffer = tbuf;
        TName.Length = (USHORT)(tlen * sizeof(WCHAR));
        TName.MaximumLength = TName.Length + sizeof(WCHAR);

        Status2 = NtfsParseStreamPath(&TName, &TStream, &TKind);
        if (NT_SUCCESS(Status2))
        {
            Status2 = NtfsGetFCBForFile(&Vcb, &ParentFcb, &TypedFcb, tbuf, FALSE);
            if (ParentFcb) { NtfsReleaseFCB(&Vcb, ParentFcb); ParentFcb = NULL; }
        }
        CHECK(NT_SUCCESS(Status2) && TKind == NtfsStreamTypeIndexAllocation &&
              TypedFcb != NULL && TypedFcb == DirFcb,
              "typed dir open shares the plain dir FCB (0x%x)", (unsigned)Status2);

        if (TypedFcb) NtfsReleaseFCB(&Vcb, TypedFcb);
        if (DirFcb) NtfsReleaseFCB(&Vcb, DirFcb);

        /* Raw (unnormalized) names through the FCB walk exercise the
         * defensive re-parse and target-kind checks in NtfsDirFindFile -
         * the path internal callers take. */
        TypedFcb = NULL;
        Status = NtfsGetFCBForFile(&Vcb, &ParentFcb, &TypedFcb, L"\\ads.txt::$INDEX_ALLOCATION", FALSE);
        CHECK(Status == STATUS_NOT_A_DIRECTORY,
              "raw \\ads.txt::$INDEX_ALLOCATION -> STATUS_NOT_A_DIRECTORY (0x%x)", (unsigned)Status);
        if (TypedFcb) { NtfsReleaseFCB(&Vcb, TypedFcb); TypedFcb = NULL; }

        Status = NtfsGetFCBForFile(&Vcb, &ParentFcb, &TypedFcb, L"\\subdir::$DATA", FALSE);
        CHECK(Status == STATUS_FILE_IS_A_DIRECTORY,
              "raw \\subdir::$DATA -> STATUS_FILE_IS_A_DIRECTORY (0x%x)", (unsigned)Status);
        if (TypedFcb) { NtfsReleaseFCB(&Vcb, TypedFcb); TypedFcb = NULL; }

        Status = NtfsGetFCBForFile(&Vcb, &ParentFcb, &TypedFcb, L"\\subdir::$INDEX_ALLOCATION", FALSE);
        CHECK(NT_SUCCESS(Status) && TypedFcb != NULL &&
              NtfsFCBIsDirectory(TypedFcb) &&
              wcscmp(TypedFcb->PathName, L"\\subdir") == 0 &&
              TypedFcb->Stream[0] == 0,
              "raw \\subdir::$INDEX_ALLOCATION opens the directory (0x%x)", (unsigned)Status);
        if (ParentFcb) { NtfsReleaseFCB(&Vcb, ParentFcb); ParentFcb = NULL; }
        if (TypedFcb) { NtfsReleaseFCB(&Vcb, TypedFcb); TypedFcb = NULL; }

        Status = NtfsGetFCBForFile(&Vcb, &ParentFcb, &TypedFcb, L"\\subdir:bogus:$INDEX_ALLOCATION", FALSE);
        CHECK(Status == STATUS_OBJECT_NAME_INVALID,
              "raw \\subdir:bogus:$INDEX_ALLOCATION -> STATUS_OBJECT_NAME_INVALID (0x%x)", (unsigned)Status);
        if (TypedFcb) { NtfsReleaseFCB(&Vcb, TypedFcb); TypedFcb = NULL; }

        Status = NtfsGetFCBForFile(&Vcb, &ParentFcb, &TypedFcb, L"\\ads.txt:s1:$BITMAP", FALSE);
        CHECK(Status == STATUS_OBJECT_NAME_INVALID,
              "raw \\ads.txt:s1:$BITMAP -> STATUS_OBJECT_NAME_INVALID (0x%x)", (unsigned)Status);
        if (TypedFcb) { NtfsReleaseFCB(&Vcb, TypedFcb); TypedFcb = NULL; }
    }

    /* ---- Phase 7: stream deletion ---- */
    printf("\n=== Phase 7: NtfsDeleteStream ===\n");
    {
        NTFS_FCB StreamFcb;

        /* Resident victim: 'zeta'. */
        memset(&StreamFcb, 0, sizeof(StreamFcb));
        StreamFcb.Identifier.Type = NTFS_TYPE_FCB;
        StreamFcb.MFTIndex = FileMft;
        StreamFcb.Vcb = &Vcb;
        StreamFcb.LinkCount = 1;
        wcscpy(StreamFcb.PathName, L"\\ads.txt:zeta");
        wcscpy(StreamFcb.Stream, L"zeta");

        Status = NtfsDeleteStream(&Vcb, &StreamFcb);
        CHECK(NT_SUCCESS(Status), "delete resident stream 'zeta' (0x%x)", (unsigned)Status);
        CHECK(StreamFcb.LinkCount == 0, "deleted stream FCB no longer satisfies lookups");

        CHECK(read_stream_data(&Vcb, FileMft, L"zeta", buf, sizeof(buf)) == 0,
              "'zeta' gone after delete");

        /* Non-resident victim: 'Big'. */
        memset(&StreamFcb, 0, sizeof(StreamFcb));
        StreamFcb.Identifier.Type = NTFS_TYPE_FCB;
        StreamFcb.MFTIndex = FileMft;
        StreamFcb.Vcb = &Vcb;
        StreamFcb.LinkCount = 1;
        wcscpy(StreamFcb.PathName, L"\\ads.txt:Big");
        wcscpy(StreamFcb.Stream, L"Big");

        Status = NtfsDeleteStream(&Vcb, &StreamFcb);
        CHECK(NT_SUCCESS(Status), "delete non-resident stream 'Big' (0x%x)", (unsigned)Status);

        CHECK(read_stream_data(&Vcb, FileMft, L"Big", buf, sizeof(buf)) == 0,
              "'Big' gone after delete");

        /* Survivors: default + Alpha + Stream, in order, with intact data. */
        nstreams = enum_streams(&Vcb, FileMft, streams, sizeof(streams));
        CHECK(nstreams == 3 && strcmp(streams, "<default>!Alpha!Stream") == 0,
              "surviving streams '%s' (n=%d)", streams, nstreams);

        memset(buf, 0, sizeof(buf));
        CHECK(read_stream_data(&Vcb, FileMft, L"", buf, sizeof(buf)) == sizeof(default_data) &&
              memcmp(buf, default_data, sizeof(default_data)) == 0,
              "unnamed stream survives stream deletes");

        memset(buf, 0, sizeof(buf));
        CHECK(read_stream_data(&Vcb, FileMft, L"Stream", buf, sizeof(buf)) == sizeof(stream_data) &&
              memcmp(buf, stream_data, sizeof(stream_data)) == 0,
              "'Stream' survives sibling deletes with intact data");

        /* Deleting an already-gone stream is a benign no-op. */
        memset(&StreamFcb, 0, sizeof(StreamFcb));
        StreamFcb.Identifier.Type = NTFS_TYPE_FCB;
        StreamFcb.MFTIndex = FileMft;
        StreamFcb.Vcb = &Vcb;
        wcscpy(StreamFcb.PathName, L"\\ads.txt:zeta");
        wcscpy(StreamFcb.Stream, L"zeta");
        Status = NtfsDeleteStream(&Vcb, &StreamFcb);
        CHECK(NT_SUCCESS(Status), "double delete is a no-op (0x%x)", (unsigned)Status);
    }

    close(g_disk_fd);
    g_disk_fd = -1;

    printf("\n=== Summary ===\n");
    if (g_failures == 0) {
        printf("  RESULT: ALL PASS\n");
        return 0;
    }
    printf("  RESULT: %d FAILURES\n", g_failures);
    return 1;
}
