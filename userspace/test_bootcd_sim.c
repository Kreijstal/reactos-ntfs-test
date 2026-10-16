/*
 * Simulate the full bootcd NTFS install in userspace:
 *
 *   1. Create a raw disk image with MBR partition table
 *   2. Format the NTFS partition using our mkntfs
 *   3. Install FreeLDR bootloader (MBR + VBR + freeldr.sys)
 *   4. Create the ReactOS directory structure (system32, Fonts, etc.)
 *   5. Copy real build files from the ReactOS build directory
 *   6. Verify all INDX blocks are valid
 *   7. Verify all files are findable via NtfsFindMftRecord
 *
 * The resulting image should be bootable by QEMU.
 *
 * Usage:
 *   REACTOS_BUILD=/path/to/reactos/build ./test_bootcd_sim [image.img]
 *
 * Environment:
 *   REACTOS_BUILD  — path to the ReactOS build directory (default: ../../reactos/build)
 *   REACTOS_SRC    — path to the ReactOS source directory (default: ../../reactos)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>

#include "ntfs.h"

/* mkntfs interface */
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

/* ---- Globals ---- */

static int g_disk_fd = -1;
static ULONGLONG g_partition_offset = 0;  /* byte offset of NTFS partition */

static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

/* ---- Disk I/O (partition-relative) ---- */

NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                      ULONG Length, ULONG SectorSize, PUCHAR Buffer, BOOLEAN Override)
{
    (void)DeviceObject; (void)SectorSize; (void)Override;
    if (g_disk_fd < 0) return STATUS_UNSUCCESSFUL;
    ssize_t r = pread(g_disk_fd, Buffer, Length, g_partition_offset + StartingOffset);
    if (r < 0) return STATUS_UNSUCCESSFUL;
    if ((ULONG)r < Length) return STATUS_END_OF_FILE;
    return STATUS_SUCCESS;
}

NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject, LONGLONG StartingOffset,
                       ULONG Length, ULONG SectorSize, const PUCHAR Buffer)
{
    (void)DeviceObject; (void)SectorSize;
    if (g_disk_fd < 0) return STATUS_MEDIA_WRITE_PROTECTED;
    ssize_t w = pwrite(g_disk_fd, Buffer, Length, g_partition_offset + StartingOffset);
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

/* ---- NtfsCreateEmptyFileRecord ---- */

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

/* ---- Cluster allocation ---- */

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
{ (void)DeviceExt; (void)FileRecord; (void)Stream; (void)StreamLength;
  if (AllocatedSize) *AllocatedSize = 0; return 0; }

ULONGLONG NtfsGetFreeClusters(PDEVICE_EXTENSION DeviceExt)
{ (void)DeviceExt; return 100000; }

/* ---- Helpers ---- */

static void ascii_to_wchar(const char *ascii, WCHAR *out, int *out_len)
{
    int i;
    for (i = 0; ascii[i]; i++)
        out[i] = (WCHAR)(unsigned char)ascii[i];
    out[i] = 0;
    *out_len = i;
}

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

static NTFS_FCB g_VolumeFcb;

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

    memset(&g_VolumeFcb, 0, sizeof(g_VolumeFcb));
    g_VolumeFcb.MFTIndex = NTFS_FILE_MFT;
    Vcb->VolumeFcb = (struct _FCB *)&g_VolumeFcb;

    return STATUS_SUCCESS;
}

/* ---- MBR creation ---- */

static void write_mbr(int fd, ULONG partition_lba, ULONG partition_sectors)
{
    unsigned char mbr[512];
    memset(mbr, 0, sizeof(mbr));

    /* Partition entry 0 at offset 0x1BE */
    unsigned char *pe = &mbr[0x1BE];
    pe[0] = 0x80;  /* Active/bootable */
    pe[4] = 0x07;  /* NTFS/HPFS partition type */
    /* LBA start (little-endian) */
    pe[8]  = (partition_lba >>  0) & 0xFF;
    pe[9]  = (partition_lba >>  8) & 0xFF;
    pe[10] = (partition_lba >> 16) & 0xFF;
    pe[11] = (partition_lba >> 24) & 0xFF;
    /* Sector count (little-endian) */
    pe[12] = (partition_sectors >>  0) & 0xFF;
    pe[13] = (partition_sectors >>  8) & 0xFF;
    pe[14] = (partition_sectors >> 16) & 0xFF;
    pe[15] = (partition_sectors >> 24) & 0xFF;

    /* Boot signature */
    mbr[510] = 0x55;
    mbr[511] = 0xAA;

    pwrite(fd, mbr, sizeof(mbr), 0);
}

/* ---- mkntfs I/O callbacks (partition-relative) ---- */

static int fmt_write(void *ctx, ULONGLONG offset, const void *buf, ULONG length)
{
    (void)ctx;
    ssize_t w = pwrite(g_disk_fd, buf, length, g_partition_offset + (off_t)offset);
    return (w == (ssize_t)length) ? 0 : -1;
}

static int fmt_read(void *ctx, ULONGLONG offset, void *buf, ULONG length)
{
    (void)ctx;
    ssize_t r = pread(g_disk_fd, buf, length, g_partition_offset + (off_t)offset);
    return (r == (ssize_t)length) ? 0 : -1;
}

static int fmt_flush(void *ctx)
{
    (void)ctx;
    return fsync(g_disk_fd);
}

/* ---- File record helpers ---- */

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

    FileNameAttribute->FileAttributes = IsDirectory ? NTFS_FILE_TYPE_DIRECTORY : NTFS_FILE_TYPE_ARCHIVE;
    FileNameAttribute->FileAttributes |= 0x20000000;
    FileNameAttribute->DirectoryFileReferenceNumber = ParentMftIndex;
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
    Status = AddStandardInformation(FileRecord, NextAttr, 0);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
    NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)NextAttr + NextAttr->Length);

    Status = AddFileNameDirect(FileRecord, NextAttr, ParentMftIndex, Name, NameLength, IsDirectory);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    /* Get pointer to the FILENAME_ATTRIBUTE we just created */
    {
        PNTFS_ATTR_RECORD fnAttrRec = (PNTFS_ATTR_RECORD)((ULONG_PTR)FileRecord + FileRecord->AttributeOffset);
        fnAttrRec = (PNTFS_ATTR_RECORD)((ULONG_PTR)fnAttrRec + fnAttrRec->Length);
        FilenameAttr = (PFILENAME_ATTRIBUTE)((ULONG_PTR)fnAttrRec + fnAttrRec->Resident.ValueOffset);
    }

    NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)NextAttr + NextAttr->Length);

    if (!IsDirectory) {
        Status = AddData(FileRecord, NextAttr);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }
    } else {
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

    ULONGLONG FileRef = FileMftIndex + ((ULONGLONG)FileRecord->SequenceNumber << 48);
    *OutMftIndex = FileMftIndex;

    Status = NtfsAddFilenameToDirectory(Vcb, ParentMftIndex, FileRef, FilenameAttr, FALSE);

    free(FileRecord);
    return Status;
}

static NTSTATUS write_file_data(PDEVICE_EXTENSION Vcb, ULONGLONG MftIndex,
                                const PUCHAR data, ULONG data_len)
{
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_CONTEXT DataCtx;
    NTSTATUS Status;
    ULONG AttrOffset, Written;
    LARGE_INTEGER DataSize;

    FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return STATUS_INSUFFICIENT_RESOURCES;

    Status = ReadFileRecord(Vcb, MftIndex, FileRecord);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    Status = FindAttribute(Vcb, FileRecord, AttributeData, L"", 0, &DataCtx, &AttrOffset);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    /* Grow $DATA to fit. SetResidentAttributeDataLength converts to
     * non-resident if needed and persists via UpdateFileRecord internally.
     * For simple resident resizes, it only modifies FileRecord in-place
     * (no disk write), so we must UpdateFileRecord ourselves afterward. */
    DataSize.QuadPart = data_len;
    if (DataCtx->pRecord->IsNonResident) {
        Status = SetNonResidentAttributeDataLength(Vcb, DataCtx, AttrOffset,
                                                    FileRecord, &DataSize);
    } else {
        Status = SetResidentAttributeDataLength(Vcb, DataCtx, AttrOffset,
                                                 FileRecord, &DataSize);
        /* SetResidentAttributeDataLength may have only modified FileRecord
         * in-place without persisting.  Write it back so re-read sees it. */
        if (NT_SUCCESS(Status)) {
            Status = UpdateFileRecord(Vcb, MftIndex, FileRecord);
        }
    }
    if (!NT_SUCCESS(Status)) {
        ReleaseAttributeContext(DataCtx);
        free(FileRecord);
        return Status;
    }

    /* Re-read and re-find (attribute may have been converted or moved) */
    ReleaseAttributeContext(DataCtx);
    Status = ReadFileRecord(Vcb, MftIndex, FileRecord);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    Status = FindAttribute(Vcb, FileRecord, AttributeData, L"", 0, &DataCtx, &AttrOffset);
    if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

    ASSERT(DataCtx->pRecord->IsNonResident ||
           data_len <= DataCtx->pRecord->Resident.ValueLength);

    Status = WriteAttribute(Vcb, DataCtx, 0, data, data_len, &Written, FileRecord);

    ReleaseAttributeContext(DataCtx);
    free(FileRecord);
    return Status;
}

/* ---- Install bootloader (MBR + VBR + freeldr.sys) ---- */

static int install_bootloader(const char *build_dir, const char *src_dir,
                               ULONG partition_lba)
{
    char path[512];
    unsigned char buf[8192];
    struct stat st;
    int fd;
    ssize_t r;

    /* 1. Install dosmbr.bin to LBA 0 */
    snprintf(path, sizeof(path), "%s/boot/freeldr/bootsect/dosmbr.bin", build_dir);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "  WARNING: Cannot open %s: %s\n", path, strerror(errno));
        fprintf(stderr, "  Skipping bootloader install (image won't be bootable)\n");
        return 0;  /* Non-fatal */
    }
    r = read(fd, buf, 446);  /* Only bootstrap code, not partition table */
    close(fd);
    if (r > 0) {
        /* Read existing MBR to preserve partition table */
        unsigned char mbr[512];
        pread(g_disk_fd, mbr, 512, 0);
        memcpy(mbr, buf, r);  /* Overwrite just the bootstrap code */
        pwrite(g_disk_fd, mbr, 512, 0);
        printf("  Installed MBR bootstrap (%zd bytes)\n", r);
    }

    /* 2. Install NTFS VBR to partition start */
    snprintf(path, sizeof(path), "%s/boot/freeldr/bootsect/ntfs.bin", build_dir);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "  WARNING: Cannot open %s\n", path);
        return 0;
    }
    if (fstat(fd, &st) < 0 || st.st_size == 0 || st.st_size > 8192) {
        close(fd);
        return 0;
    }
    r = read(fd, buf, st.st_size);
    close(fd);
    if (r > 0) {
        /* Read existing VBR to preserve BPB fields */
        unsigned char vbr[8192];
        ssize_t vbr_size = (r + 511) & ~511;
        pread(g_disk_fd, vbr, vbr_size, g_partition_offset);

        /* Copy boot code but preserve BPB (bytes 0x0B-0x53) */
        memcpy(vbr, buf, 3);           /* JMP + NOP */
        /* Skip BPB at 0x0B-0x53 */
        if (r > 0x54)
            memcpy(vbr + 0x54, buf + 0x54, r - 0x54);  /* Rest of boot code */

        pwrite(g_disk_fd, vbr, vbr_size, g_partition_offset);
        printf("  Installed NTFS VBR (%zd bytes, BPB preserved)\n", r);
    }

    printf("  Bootloader installed\n");
    return 0;
}

/* ---- Directory structure ---- */

/* Maps directory IDs from reactos.inf [Directories] section */
typedef struct {
    int id;
    const char *path;       /* relative to ReactOS install dir */
    ULONGLONG mft_index;    /* filled in during creation */
    ULONGLONG parent_mft;   /* parent directory MFT index */
} DirEntry;

static DirEntry g_dirs[] = {
    { 1, "",                    0, 0 },  /* root = ReactOS dir itself */
    { 2, "system32",            0, 0 },
    { 3, "system32\\drivers",   0, 0 },
    { 4, "Fonts",               0, 0 },
    { 5, "system32\\drivers\\etc", 0, 0 },
    { 6, "inf",                 0, 0 },
    { 7, "bin",                 0, 0 },
    { 8, "system32\\config",    0, 0 },
    { 9, "media",               0, 0 },
    {54, "winsxs",              0, 0 },
    {55, "winsxs\\manifests",   0, 0 },
    { 0, NULL,                  0, 0 },  /* sentinel */
};

static ULONGLONG g_reactos_dir_mft = 0;

static NTSTATUS create_directory_recursive(PDEVICE_EXTENSION Vcb,
                                           ULONGLONG parent_mft,
                                           const char *path,
                                           ULONGLONG *out_mft)
{
    NTSTATUS Status;
    WCHAR wname[256];
    int wlen;

    /* Check if it already exists via lookup */
    ascii_to_wchar(path, wname, &wlen);

    /* Just the last component */
    const char *last_sep = strrchr(path, '\\');
    const char *component = last_sep ? last_sep + 1 : path;

    WCHAR wcomp[256];
    int wclen;
    ascii_to_wchar(component, wcomp, &wclen);

    /* Try to find it first */
    UNICODE_STRING searchName;
    searchName.Buffer = wcomp;
    searchName.Length = wclen * sizeof(WCHAR);
    searchName.MaximumLength = searchName.Length;

    ULONG firstEntry = 0;
    ULONGLONG foundMft = 0;
    Status = NtfsFindMftRecord(Vcb, parent_mft, &searchName, &firstEntry, FALSE, FALSE, &foundMft, NULL);
    if (NT_SUCCESS(Status)) {
        *out_mft = foundMft;
        return STATUS_SUCCESS;
    }

    /* Create it */
    Status = create_file_record(Vcb, parent_mft, wcomp, wclen, TRUE, out_mft);
    return Status;
}

static int create_directory_tree(PDEVICE_EXTENSION Vcb)
{
    NTSTATUS Status;
    int failures = 0;

    printf("\n=== Creating directory structure ===\n");

    /* First create the ReactOS directory in root */
    WCHAR wname[32];
    int wlen;
    ascii_to_wchar("ReactOS", wname, &wlen);

    Status = create_file_record(Vcb, NTFS_FILE_ROOT, wname, wlen, TRUE, &g_reactos_dir_mft);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "  FAIL: create 'ReactOS' dir: 0x%x\n", (unsigned)Status);
        return 1;
    }
    printf("  Created ReactOS\\ (MFT %llu)\n", (unsigned long long)g_reactos_dir_mft);

    /* g_dirs[0] (id=1) is the ReactOS dir itself */
    g_dirs[0].mft_index = g_reactos_dir_mft;
    g_dirs[0].parent_mft = NTFS_FILE_ROOT;

    /* Create subdirectories */
    for (int i = 1; g_dirs[i].path != NULL; i++) {
        const char *path = g_dirs[i].path;
        ULONGLONG parent_mft;

        /* Determine parent: does path contain a backslash? */
        const char *sep = strchr(path, '\\');
        if (sep) {
            /* Find parent by its path prefix */
            char parent_path[256];
            int plen = sep - path;
            memcpy(parent_path, path, plen);
            parent_path[plen] = 0;

            /* Search g_dirs for parent */
            parent_mft = g_reactos_dir_mft; /* default to ReactOS dir */
            for (int j = 0; g_dirs[j].path != NULL; j++) {
                if (strcmp(g_dirs[j].path, parent_path) == 0 && g_dirs[j].mft_index != 0) {
                    parent_mft = g_dirs[j].mft_index;
                    break;
                }
            }
        } else {
            parent_mft = g_reactos_dir_mft;
        }

        g_dirs[i].parent_mft = parent_mft;

        Status = create_directory_recursive(Vcb, parent_mft, path, &g_dirs[i].mft_index);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: create dir '%s': 0x%x\n", path, (unsigned)Status);
            failures++;
        } else {
            printf("  Created ReactOS\\%s (MFT %llu)\n", path,
                   (unsigned long long)g_dirs[i].mft_index);
        }
    }

    /* Create root-level directories that usetup creates */
    static const char *root_dirs[] = {
        "Documents and Settings",
        "Program Files",
        NULL
    };
    static ULONGLONG root_dir_mfts[2];

    for (int i = 0; root_dirs[i] != NULL; i++) {
        ascii_to_wchar(root_dirs[i], wname, &wlen);
        Status = create_file_record(Vcb, NTFS_FILE_ROOT, wname, wlen, TRUE, &root_dir_mfts[i]);
        if (!NT_SUCCESS(Status)) {
            fprintf(stderr, "  FAIL: create '%s': 0x%x\n", root_dirs[i], (unsigned)Status);
            failures++;
        } else {
            printf("  Created \\%s (MFT %llu)\n", root_dirs[i], (unsigned long long)root_dir_mfts[i]);
        }
    }

    /* Create subdirectories under Documents and Settings */
    if (root_dir_mfts[0] != 0) {
        static const char *profile_dirs[] = {
            "Default User", "All Users", NULL
        };
        static const char *user_subdirs[] = {
            "Application Data", "Desktop", "Favorites", "My Documents",
            "NetHood", "PrintHood", "Recent", "SendTo", "Templates",
            "Start Menu", "Local Settings", "Cookies", NULL
        };
        for (int i = 0; profile_dirs[i] != NULL; i++) {
            ULONGLONG profile_mft;
            ascii_to_wchar(profile_dirs[i], wname, &wlen);
            Status = create_file_record(Vcb, root_dir_mfts[0], wname, wlen, TRUE, &profile_mft);
            if (!NT_SUCCESS(Status)) {
                fprintf(stderr, "  FAIL: create '%s': 0x%x\n", profile_dirs[i], (unsigned)Status);
                failures++;
                continue;
            }
            printf("  Created \\Documents and Settings\\%s (MFT %llu)\n",
                   profile_dirs[i], (unsigned long long)profile_mft);

            /* Create user subdirectories */
            for (int j = 0; user_subdirs[j] != NULL; j++) {
                ULONGLONG sub_mft;
                ascii_to_wchar(user_subdirs[j], wname, &wlen);
                Status = create_file_record(Vcb, profile_mft, wname, wlen, TRUE, &sub_mft);
                if (!NT_SUCCESS(Status)) {
                    fprintf(stderr, "  FAIL: create '%s\\%s': 0x%x\n",
                            profile_dirs[i], user_subdirs[j], (unsigned)Status);
                    failures++;
                } else {
                    printf("  Created ...\\%s\\%s (MFT %llu)\n",
                           profile_dirs[i], user_subdirs[j], (unsigned long long)sub_mft);
                }
            }

            /* Local Settings subdirs */
            {
                ULONGLONG ls_mft = 0;
                /* Find Local Settings MFT */
                ascii_to_wchar("Local Settings", wname, &wlen);
                ULONG fe = 0;
                NtfsFindMftRecord(Vcb, profile_mft, &(UNICODE_STRING){wlen*sizeof(WCHAR), wlen*sizeof(WCHAR), wname},
                                  &fe, FALSE, FALSE, &ls_mft, NULL);
                if (ls_mft != 0) {
                    static const char *ls_subdirs[] = {
                        "Application Data", "Temp", "Temporary Internet Files", "History", NULL
                    };
                    for (int k = 0; ls_subdirs[k] != NULL; k++) {
                        ULONGLONG sub2_mft;
                        ascii_to_wchar(ls_subdirs[k], wname, &wlen);
                        Status = create_file_record(Vcb, ls_mft, wname, wlen, TRUE, &sub2_mft);
                        if (!NT_SUCCESS(Status)) failures++;
                    }
                }
            }

            /* Start Menu -> Programs -> Startup */
            {
                ULONGLONG sm_mft = 0;
                ascii_to_wchar("Start Menu", wname, &wlen);
                ULONG fe = 0;
                NtfsFindMftRecord(Vcb, profile_mft, &(UNICODE_STRING){wlen*sizeof(WCHAR), wlen*sizeof(WCHAR), wname},
                                  &fe, FALSE, FALSE, &sm_mft, NULL);
                if (sm_mft != 0) {
                    ULONGLONG prog_mft;
                    ascii_to_wchar("Programs", wname, &wlen);
                    Status = create_file_record(Vcb, sm_mft, wname, wlen, TRUE, &prog_mft);
                    if (NT_SUCCESS(Status)) {
                        ULONGLONG startup_mft;
                        ascii_to_wchar("Startup", wname, &wlen);
                        create_file_record(Vcb, prog_mft, wname, wlen, TRUE, &startup_mft);
                    }
                }
            }
        }
    }

    /* Create Program Files\Common Files */
    if (root_dir_mfts[1] != 0) {
        ULONGLONG cf_mft;
        ascii_to_wchar("Common Files", wname, &wlen);
        Status = create_file_record(Vcb, root_dir_mfts[1], wname, wlen, TRUE, &cf_mft);
        if (!NT_SUCCESS(Status)) failures++;
        else printf("  Created \\Program Files\\Common Files (MFT %llu)\n", (unsigned long long)cf_mft);
    }

    /* Create freeldr.ini and boot.ini in root */
    {
        ULONGLONG file_mft;
        const char *boot_files[] = { "freeldr.ini", "boot.ini", NULL };
        const char *boot_data[] = {
            "[FREELOADER]\nDefaultOS=ReactOS\nTimeOut=10\n[Operating Systems]\nReactOS=\"ReactOS\"\n",
            "[boot loader]\ntimeout=30\ndefault=multi(0)disk(0)rdisk(0)partition(1)\\ReactOS\n",
        };
        for (int i = 0; boot_files[i] != NULL; i++) {
            ascii_to_wchar(boot_files[i], wname, &wlen);
            Status = create_file_record(Vcb, NTFS_FILE_ROOT, wname, wlen, FALSE, &file_mft);
            if (NT_SUCCESS(Status)) {
                write_file_data(Vcb, file_mft, (PUCHAR)boot_data[i], strlen(boot_data[i]));
                printf("  Created \\%s (MFT %llu)\n", boot_files[i], (unsigned long long)file_mft);
            }
        }
    }

    /* Copy freeldr.sys and rosload.exe to root (VBR looks for freeldr.sys here) */
    {
        const char *bl_src = getenv("REACTOS_BUILD");
        if (!bl_src) bl_src = "../reactos/build";
        static const char *boot_binaries[] = { "freeldr.sys", "rosload.exe", NULL };
        static const char *boot_paths[] = {
            "boot/freeldr/freeldr/freeldr.sys",
            "boot/freeldr/freeldr/rosload.exe",
        };
        for (int i = 0; boot_binaries[i] != NULL; i++) {
            char fpath[512];
            snprintf(fpath, sizeof(fpath), "%s/%s", bl_src, boot_paths[i]);
            int bfd = open(fpath, O_RDONLY);
            if (bfd < 0) {
                fprintf(stderr, "  FAIL: cannot open %s\n", fpath);
                failures++;
                continue;
            }
            struct stat bst;
            fstat(bfd, &bst);
            PUCHAR bdata = (PUCHAR)malloc(bst.st_size);
            read(bfd, bdata, bst.st_size);
            close(bfd);

            ULONGLONG file_mft;
            ascii_to_wchar(boot_binaries[i], wname, &wlen);
            Status = create_file_record(Vcb, NTFS_FILE_ROOT, wname, wlen, FALSE, &file_mft);
            if (NT_SUCCESS(Status)) {
                write_file_data(Vcb, file_mft, bdata, bst.st_size);
                printf("  Created \\%s (%lld bytes, MFT %llu)\n",
                       boot_binaries[i], (long long)bst.st_size, (unsigned long long)file_mft);
            } else {
                fprintf(stderr, "  FAIL create \\%s: 0x%x\n", boot_binaries[i], (unsigned)Status);
                failures++;
            }
            free(bdata);
        }
    }

    return failures;
}

static ULONGLONG get_dir_mft_for_id(int dir_id)
{
    for (int i = 0; g_dirs[i].path != NULL; i++) {
        if (g_dirs[i].id == dir_id)
            return g_dirs[i].mft_index;
    }
    return g_reactos_dir_mft;  /* fallback to ReactOS dir */
}

/* ---- Parse txtsetup.sif + reactos.inf and copy files ---- */

typedef struct {
    char filename[256];
    char source_path[512];
    int  dir_id;
    int  created;  /* set to 1 after successful create+write */
} FileEntry;

/* Parse a cmake-generated lst file (target=source format) with a specific prefix.
 * e.g. prefix="livecd/reactos/" or "bootcd/reactos/" */
static int parse_lst_with_prefix(const char *lst_path, const char *prefix,
                                  FileEntry *entries, int max_entries)
{
    FILE *f = fopen(lst_path, "r");
    if (!f) return 0;

    char line[1024];
    int count = 0;
    int prefix_len = strlen(prefix);

    while (fgets(line, sizeof(line), f) && count < max_entries) {
        line[strcspn(line, "\r\n")] = 0;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;

        char *target = line;
        char *source = eq + 1;

        /* Only process entries with our prefix */
        if (strncmp(target, prefix, prefix_len) != 0) continue;
        target += prefix_len;

        /* Determine dir_id from target path */
        int dir_id = 1;
        char filename[256];

        if (strncmp(target, "system32/drivers/etc/", 20) == 0) {
            dir_id = 5; strncpy(filename, target + 20, sizeof(filename) - 1);
        } else if (strncmp(target, "system32/drivers/", 17) == 0) {
            dir_id = 3; strncpy(filename, target + 17, sizeof(filename) - 1);
        } else if (strncmp(target, "system32/", 9) == 0) {
            dir_id = 2; strncpy(filename, target + 9, sizeof(filename) - 1);
        } else if (strncmp(target, "Fonts/", 6) == 0) {
            dir_id = 4; strncpy(filename, target + 6, sizeof(filename) - 1);
        } else if (strncmp(target, "inf/", 4) == 0) {
            dir_id = 6; strncpy(filename, target + 4, sizeof(filename) - 1);
        } else if (strncmp(target, "bin/", 4) == 0) {
            dir_id = 7; strncpy(filename, target + 4, sizeof(filename) - 1);
        } else if (strncmp(target, "media/", 6) == 0) {
            dir_id = 9; strncpy(filename, target + 6, sizeof(filename) - 1);
        } else if (strncmp(target, "winsxs/manifests/", 17) == 0) {
            dir_id = 55; strncpy(filename, target + 17, sizeof(filename) - 1);
        } else if (strncmp(target, "winsxs/", 7) == 0) {
            dir_id = 54; strncpy(filename, target + 7, sizeof(filename) - 1);
        } else {
            strncpy(filename, target, sizeof(filename) - 1);
        }
        filename[sizeof(filename) - 1] = 0;

        /* Skip entries with subdirectories in the filename */
        if (strchr(filename, '/')) continue;

        struct stat st;
        if (stat(source, &st) != 0 || st.st_size == 0 || st.st_size > 64 * 1024 * 1024)
            continue;

        strncpy(entries[count].filename, filename, sizeof(entries[count].filename) - 1);
        strncpy(entries[count].source_path, source, sizeof(entries[count].source_path) - 1);
        entries[count].dir_id = dir_id;
        count++;
    }

    fclose(f);
    return count;
}

/* Parse the bootcd manifest (target=source format) */
static int parse_manifest(const char *manifest_path, FileEntry *entries, int max_entries)
{
    FILE *f = fopen(manifest_path, "r");
    if (!f) return 0;

    char line[1024];
    int count = 0;

    while (fgets(line, sizeof(line), f) && count < max_entries) {
        line[strcspn(line, "\r\n")] = 0;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;

        char *target = line;
        char *source = eq + 1;

        /* Only process reactos/ entries */
        if (strncmp(target, "reactos/", 8) != 0) continue;
        target += 8;  /* skip "reactos/" prefix */

        /* Determine dir_id from target path */
        int dir_id = 1;  /* default: ReactOS root */
        char filename[256];

        if (strncmp(target, "system32/drivers/", 17) == 0) {
            dir_id = 3;
            strncpy(filename, target + 17, sizeof(filename) - 1);
        } else if (strncmp(target, "system32/", 9) == 0) {
            dir_id = 2;
            strncpy(filename, target + 9, sizeof(filename) - 1);
        } else if (strncmp(target, "Fonts/", 6) == 0) {
            dir_id = 4;
            strncpy(filename, target + 6, sizeof(filename) - 1);
        } else if (strncmp(target, "inf/", 4) == 0) {
            dir_id = 6;
            strncpy(filename, target + 4, sizeof(filename) - 1);
        } else if (strncmp(target, "bin/", 4) == 0) {
            dir_id = 7;
            strncpy(filename, target + 4, sizeof(filename) - 1);
        } else if (strncmp(target, "media/", 6) == 0) {
            dir_id = 9;
            strncpy(filename, target + 6, sizeof(filename) - 1);
        } else if (strncmp(target, "winsxs/", 7) == 0) {
            dir_id = 54;
            strncpy(filename, target + 7, sizeof(filename) - 1);
        } else {
            /* File directly in ReactOS/ */
            strncpy(filename, target, sizeof(filename) - 1);
        }
        filename[sizeof(filename) - 1] = 0;

        /* Skip subdirectories in filenames (we only handle flat dirs) */
        if (strchr(filename, '/')) continue;

        struct stat st;
        if (stat(source, &st) != 0 || st.st_size == 0 || st.st_size > 64 * 1024 * 1024)
            continue;

        strncpy(entries[count].filename, filename, sizeof(entries[count].filename) - 1);
        strncpy(entries[count].source_path, source, sizeof(entries[count].source_path) - 1);
        entries[count].dir_id = dir_id;
        count++;
    }

    fclose(f);
    return count;
}

static int copy_files(PDEVICE_EXTENSION Vcb, FileEntry *entries, int count)
{
    NTSTATUS Status;
    int failures = 0;
    int created = 0;

    printf("\n=== Copying %d files ===\n", count);

    for (int i = 0; i < count; i++) {
        ULONGLONG dir_mft = get_dir_mft_for_id(entries[i].dir_id);
        if (dir_mft == 0) {
            fprintf(stderr, "  SKIP '%s': no directory for id %d\n",
                    entries[i].filename, entries[i].dir_id);
            continue;
        }

        /* Read source file */
        struct stat st;
        if (stat(entries[i].source_path, &st) != 0) continue;
        /* The .lst also names directories (e.g. boot/empty); only regular
         * files are copied. */
        if (!S_ISREG(st.st_mode)) continue;

        ULONG fsize = (ULONG)st.st_size;
        PUCHAR filedata = (PUCHAR)malloc(fsize);
        if (!filedata) {
            fprintf(stderr, "  FAIL malloc(%u) for '%s'\n", fsize, entries[i].source_path);
            failures++; continue;
        }

        int fd = open(entries[i].source_path, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "  FAIL open '%s'\n", entries[i].source_path);
            free(filedata); failures++; continue;
        }
        if (read(fd, filedata, fsize) != (ssize_t)fsize) {
            fprintf(stderr, "  FAIL short read of '%s' (%u bytes)\n", entries[i].source_path, fsize);
            close(fd); free(filedata); failures++; continue;
        }
        close(fd);

        /* Create file record */
        WCHAR wname[256];
        int wlen;
        ascii_to_wchar(entries[i].filename, wname, &wlen);

        ULONGLONG file_mft;
        Status = create_file_record(Vcb, dir_mft, wname, wlen, FALSE, &file_mft);
        if (!NT_SUCCESS(Status)) {
            free(filedata);
            if (Status == STATUS_DISK_FULL) {
                fprintf(stderr, "  DISK FULL after %d files (at '%s')\n",
                        created, entries[i].filename);
                break;
            }
            fprintf(stderr, "  FAIL create '%s' in dir %d: 0x%x\n",
                    entries[i].filename, entries[i].dir_id, (unsigned)Status);
            failures++;
            if (failures > 10) {
                fprintf(stderr, "  Too many failures, stopping.\n");
                break;
            }
            continue;
        }

        /* Write file data */
        Status = write_file_data(Vcb, file_mft, filedata, fsize);
        free(filedata);

        if (!NT_SUCCESS(Status)) {
            if (Status == STATUS_DISK_FULL) {
                fprintf(stderr, "  DISK FULL after %d files (at '%s')\n",
                        created, entries[i].filename);
                break;
            }
            fprintf(stderr, "  FAIL write '%s': 0x%x\n",
                    entries[i].filename, (unsigned)Status);
            failures++;
            if (failures > 10) {
                fprintf(stderr, "  Too many failures, stopping.\n");
                break;
            }
            continue;
        }

        entries[i].created = 1;
        created++;
        if (created % 50 == 0)
            printf("  Created %d/%d files...\n", created, count);
    }

    printf("  Created %d files (%d failures)\n", created, failures);
    return failures;
}

/* ---- INDX verification ---- */

static int verify_index_blocks(PDEVICE_EXTENSION Vcb, ULONGLONG DirMftIndex, const char *name)
{
    PFILE_RECORD_HEADER DirRecord;
    PNTFS_ATTR_CONTEXT IdxAllocCtx;
    ULONGLONG DataSize;
    ULONG IndexBlockSize = Vcb->NtfsInfo.BytesPerIndexRecord;
    ULONG NumBlocks, ValidBlocks = 0, CorruptBlocks = 0;
    PUCHAR Buffer;
    NTSTATUS Status;

    DirRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    Status = ReadFileRecord(Vcb, DirMftIndex, DirRecord);
    if (!NT_SUCCESS(Status)) { free(DirRecord); return -1; }

    Status = FindAttribute(Vcb, DirRecord, AttributeIndexAllocation, L"$I30", 4, &IdxAllocCtx, NULL);
    if (!NT_SUCCESS(Status)) {
        /* No INDEX_ALLOCATION — small directory */
        free(DirRecord);
        return 0;
    }

    DataSize = AttributeDataLength(IdxAllocCtx->pRecord);
    NumBlocks = (ULONG)(DataSize / IndexBlockSize);

    Buffer = (PUCHAR)malloc(IndexBlockSize);
    for (ULONG i = 0; i < NumBlocks; i++) {
        ULONG BytesRead = ReadAttribute(Vcb, IdxAllocCtx,
                                         (ULONGLONG)i * IndexBlockSize,
                                         (PCHAR)Buffer, IndexBlockSize);
        if (BytesRead != IndexBlockSize) {
            CorruptBlocks++;
            continue;
        }

        if (memcmp(Buffer, "INDX", 4) == 0)
            ValidBlocks++;
        else
            CorruptBlocks++;
    }

    free(Buffer);
    ReleaseAttributeContext(IdxAllocCtx);
    free(DirRecord);

    if (CorruptBlocks > 0) {
        printf("  \033[31m%s: %u/%u INDX blocks CORRUPT (%u%%)\033[0m\n",
               name, CorruptBlocks, NumBlocks,
               NumBlocks ? (CorruptBlocks * 100 / NumBlocks) : 0);
    } else if (NumBlocks > 0) {
        printf("  \033[32m%s: %u INDX blocks OK\033[0m\n", name, NumBlocks);
    }

    return CorruptBlocks;
}

/* ---- Main ---- */

int main(int argc, char *argv[])
{
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_bootcd.img";
    const char *build_dir = getenv("REACTOS_BUILD");
    const char *src_dir = getenv("REACTOS_SRC");
    int size_mb = 1024;  /* Large enough for all hybridcd files */
    ULONG partition_lba = 2048;  /* Standard 1MB alignment */

    if (!build_dir) build_dir = "../../reactos/build";
    if (!src_dir) src_dir = "../../reactos";

    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    printf("=== ReactOS Bootcd Install Simulation ===\n");
    printf("  Build dir: %s\n", build_dir);
    printf("  Source dir: %s\n", src_dir);
    printf("  Image: %s (%d MB)\n", imgpath, size_mb);

    /* ---- Phase 1: Create partitioned disk image ---- */
    printf("\n=== Phase 1: Creating disk image with MBR ===\n");

    off_t img_size = (off_t)size_mb * 1024 * 1024;
    ULONG total_sectors = (ULONG)(img_size / 512);
    ULONG partition_sectors = total_sectors - partition_lba;

    g_disk_fd = open(imgpath, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (g_disk_fd < 0) { perror("open"); return 1; }
    if (ftruncate(g_disk_fd, img_size) < 0) { perror("ftruncate"); close(g_disk_fd); return 1; }

    /* Fill with 0x3F to simulate non-zeroed disk (makes corruption visible) */
    {
        unsigned char fill[4096];
        memset(fill, 0x3F, sizeof(fill));
        for (off_t off = 0; off < img_size; off += sizeof(fill))
            pwrite(g_disk_fd, fill, sizeof(fill), off);
    }

    write_mbr(g_disk_fd, partition_lba, partition_sectors);
    printf("  MBR written: partition at LBA %u, %u sectors\n", partition_lba, partition_sectors);

    g_partition_offset = (ULONGLONG)partition_lba * 512;

    /* ---- Phase 2: Format NTFS ---- */
    printf("\n=== Phase 2: Formatting NTFS partition ===\n");

    MKNTFS_IO io = { .context = NULL, .write = fmt_write, .read = fmt_read, .flush = fmt_flush };
    MKNTFS_PARAMS params = {
        .total_sectors = partition_sectors,
        .sector_size = 512,
        .cluster_size = 4096,
        .mft_record_size = 1024,
        .index_record_size = 4096,
        .label = NULL,
        .serial_number = 0x1234567890ABCDEFULL,
        .hidden_sectors = partition_lba,
        .quick_format = 1,
    };

    int ret = mkntfs_format(&io, &params);
    if (ret < 0) {
        fprintf(stderr, "mkntfs_format failed: %d\n", ret);
        close(g_disk_fd);
        return 1;
    }
    fsync(g_disk_fd);
    printf("  NTFS formatted (HiddenSectors=%u)\n", partition_lba);

    /* ---- Phase 3: Initialize NTFS driver ---- */
    printf("\n=== Phase 3: Initializing NTFS driver ===\n");

    DEVICE_EXTENSION Vcb;
    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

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

    /* ---- Phase 4: Install bootloader ---- */
    printf("\n=== Phase 4: Installing bootloader ===\n");
    install_bootloader(build_dir, src_dir, partition_lba);

    /* ---- Phase 5: Create directory structure ---- */
    int dir_failures = create_directory_tree(&Vcb);
    if (dir_failures > 0) {
        fprintf(stderr, "Directory creation had %d failures\n", dir_failures);
    }

    /* ---- Phase 6: Copy files ---- */
    static FileEntry file_entries[4096];
    int total_files = 0;

    /* Parse deterministic cmake-generated file lists.
     * The hybridcd.Debug.lst has the full set (bootcd + livecd).
     * We load the livecd/reactos/ entries which match the real install. */
    {
        char lst_path[512];

        /* Try hybridcd first (has the most files) */
        snprintf(lst_path, sizeof(lst_path), "%s/boot/hybridcd.Debug.lst", build_dir);
        int n = parse_lst_with_prefix(lst_path, "livecd/reactos/",
                                       file_entries + total_files, 4096 - total_files);
        if (n > 0) {
            printf("  Loaded %d files from hybridcd (livecd/reactos/)\n", n);
            total_files += n;
        }

        /* Also add bootcd-only entries (may have files not in livecd) */
        n = parse_lst_with_prefix(lst_path, "bootcd/reactos/",
                                   file_entries + total_files, 4096 - total_files);
        /* Deduplicate against already-loaded entries */
        int deduped = 0;
        for (int i = 0; i < n; i++) {
            int dup = 0;
            for (int j = 0; j < total_files; j++) {
                if (strcasecmp(file_entries[total_files + i].filename,
                               file_entries[j].filename) == 0 &&
                    file_entries[total_files + i].dir_id == file_entries[j].dir_id) {
                    dup = 1; break;
                }
            }
            if (!dup) {
                if (deduped != i)
                    file_entries[total_files + deduped] = file_entries[total_files + i];
                deduped++;
            }
        }
        if (deduped > 0) {
            printf("  Loaded %d additional files from hybridcd (bootcd/reactos/)\n", deduped);
            total_files += deduped;
        }

        /* Fallback: if hybridcd not available, use bootcd.Debug.lst */
        if (total_files == 0) {
            snprintf(lst_path, sizeof(lst_path), "%s/boot/bootcd.Debug.lst", build_dir);
            n = parse_manifest(lst_path, file_entries, 4096);
            if (n > 0) {
                printf("  Loaded %d files from bootcd manifest (fallback)\n", n);
                total_files = n;
            }
        }
    }

    /* Count files per directory */
    {
        int per_dir[100];
        memset(per_dir, 0, sizeof(per_dir));
        for (int i = 0; i < total_files; i++) {
            if (file_entries[i].dir_id < 100)
                per_dir[file_entries[i].dir_id]++;
        }
        printf("  Files per directory:\n");
        for (int i = 0; i < 100; i++) {
            if (per_dir[i] > 0) {
                const char *name = "?";
                for (int j = 0; g_dirs[j].path != NULL; j++) {
                    if (g_dirs[j].id == i) { name = g_dirs[j].path; break; }
                }
                printf("    dir %d (%s): %d files\n", i, name, per_dir[i]);
            }
        }
    }

    int copy_failures = copy_files(&Vcb, file_entries, total_files);

    /* ---- Phase 6b: Create registry hive files ---- */
    printf("\n=== Phase 6b: Creating registry hive files ===\n");
    {
        static const char *hive_names[] = {
            "SYSTEM", "SOFTWARE", "DEFAULT", "SAM", "SECURITY",
            NULL
        };

        /* Find config directory MFT index */
        ULONGLONG config_mft = 0;
        for (int i = 0; g_dirs[i].path != NULL; i++) {
            if (g_dirs[i].id == 8 && g_dirs[i].mft_index != 0) {
                config_mft = g_dirs[i].mft_index;
                break;
            }
        }

        if (config_mft == 0) {
            fprintf(stderr, "  WARNING: config directory not found, skipping hives\n");
        } else {
            /* Try to read real hives from mkhive output */
            const char *hive_dir = getenv("HIVE_DIR");
            if (!hive_dir) hive_dir = "/tmp/hives";

            int hive_failures = 0;
            for (int i = 0; hive_names[i] != NULL; i++) {
                WCHAR wname[256];
                int wlen;
                ULONGLONG file_mft;
                ascii_to_wchar(hive_names[i], wname, &wlen);

                Status = create_file_record(&Vcb, config_mft, wname, wlen, FALSE, &file_mft);
                if (!NT_SUCCESS(Status)) {
                    fprintf(stderr, "  FAIL create hive '%s': 0x%x\n", hive_names[i], (unsigned)Status);
                    hive_failures++;
                    continue;
                }

                /* Read real hive data from mkhive output */
                char hive_path[512];
                snprintf(hive_path, sizeof(hive_path), "%s/%s", hive_dir, hive_names[i]);
                int hfd = open(hive_path, O_RDONLY);
                PUCHAR hive_data = NULL;
                ULONG sz = 0;
                if (hfd >= 0) {
                    struct stat hst;
                    fstat(hfd, &hst);
                    sz = (ULONG)hst.st_size;
                    hive_data = (PUCHAR)malloc(sz);
                    if (hive_data) read(hfd, hive_data, sz);
                    close(hfd);
                } else {
                    /* Fallback: create a minimal fake hive */
                    sz = 8192;
                    hive_data = (PUCHAR)calloc(1, sz);
                    if (hive_data) memcpy(hive_data, "regf", 4);
                }

                if (hive_data) {
                    Status = write_file_data(&Vcb, file_mft, hive_data, sz);
                    free(hive_data);
                    if (!NT_SUCCESS(Status)) {
                        fprintf(stderr, "  FAIL write hive '%s': 0x%x\n", hive_names[i], (unsigned)Status);
                        hive_failures++;
                        continue;
                    }
                }

                printf("  Created hive: %s (%u bytes, MFT %llu)\n",
                       hive_names[i], sz, (unsigned long long)file_mft);
            }
            if (hive_failures > 0)
                copy_failures += hive_failures;
        }
    }

    /* ---- Phase 7: Verify INDX integrity ---- */
    printf("\n=== Phase 7: Verifying INDX integrity ===\n");

    int total_corrupt = 0;
    total_corrupt += verify_index_blocks(&Vcb, NTFS_FILE_ROOT, "\\");
    total_corrupt += verify_index_blocks(&Vcb, g_reactos_dir_mft, "ReactOS");

    for (int i = 1; g_dirs[i].path != NULL; i++) {
        if (g_dirs[i].mft_index != 0) {
            char label[256];
            snprintf(label, sizeof(label), "ReactOS\\%s", g_dirs[i].path);
            int c = verify_index_blocks(&Vcb, g_dirs[i].mft_index, label);
            if (c > 0) total_corrupt += c;
        }
    }

    /* ---- Phase 8: Simulate cold reboot ---- */
    printf("\n=== Phase 8: Simulating cold reboot ===\n");

    /* Tear down all in-memory state */
    if (Vcb.MFTContext)
        ReleaseAttributeContext(Vcb.MFTContext);
    if (Vcb.MasterFileTable)
        free(Vcb.MasterFileTable);
    fsync(g_disk_fd);
    close(g_disk_fd);
    g_disk_fd = -1;

    /* Zero everything — nothing survives the "reboot" */
    memset(&Vcb, 0, sizeof(Vcb));
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    /* Reopen from scratch (read-only, like a cold boot) */
    g_disk_fd = open(imgpath, O_RDONLY);
    if (g_disk_fd < 0) { perror("cold-boot reopen"); return 1; }

    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "Cold-boot InitVcb failed: 0x%x\n", (unsigned)Status);
        return 1;
    }
    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) {
        fprintf(stderr, "Cold-boot SetupMft failed: 0x%x\n", (unsigned)Status);
        return 1;
    }
    printf("  Cold-boot Vcb ready.\n");

    /* ---- Phase 9: Verify file lookups (cold boot) ---- */
    printf("\n=== Phase 9: Verifying file lookups (cold boot) ===\n");
    int lookup_failures = 0;
    int lookup_total = 0;
    int lookup_skipped = 0;

    for (int i = 0; i < total_files; i++) {
        if (!file_entries[i].created) { lookup_skipped++; continue; }

        ULONGLONG dir_mft = get_dir_mft_for_id(file_entries[i].dir_id);
        if (dir_mft == 0) { lookup_skipped++; continue; }

        WCHAR wname[256];
        int wlen;
        ascii_to_wchar(file_entries[i].filename, wname, &wlen);

        UNICODE_STRING searchName;
        searchName.Buffer = wname;
        searchName.Length = wlen * sizeof(WCHAR);
        searchName.MaximumLength = searchName.Length;

        ULONG firstEntry = 0;
        ULONGLONG foundMft = 0;
        Status = NtfsFindMftRecord(&Vcb, dir_mft, &searchName, &firstEntry, FALSE, FALSE, &foundMft, NULL);
        lookup_total++;
        if (!NT_SUCCESS(Status)) {
            if (lookup_failures < 30) {
                fprintf(stderr, "  LOOKUP FAIL: '%s' in dir %d (mft %llu): 0x%x\n",
                        file_entries[i].filename, file_entries[i].dir_id,
                        (unsigned long long)dir_mft, (unsigned)Status);
            }
            lookup_failures++;
        }
    }

    printf("  Lookups: %d/%d passed (%d failed, %d skipped)\n",
           lookup_total - lookup_failures, lookup_total, lookup_failures, lookup_skipped);

    /* ---- Summary ---- */
    printf("\n=== Summary ===\n");
    printf("  Image: %s\n", imgpath);
    printf("  Directory failures: %d\n", dir_failures);
    printf("  Copy failures: %d\n", copy_failures);
    printf("  Corrupt INDX blocks: %d\n", total_corrupt);
    printf("  Lookup failures (cold boot): %d/%d\n", lookup_failures, lookup_total);

    close(g_disk_fd);
    g_disk_fd = -1;

    if (dir_failures == 0 && copy_failures == 0 &&
        total_corrupt == 0 && lookup_failures == 0) {
        printf("\n\033[32mRESULT: ALL PASS\033[0m\n");
        return 0;
    } else {
        printf("\n\033[31mRESULT: FAIL\033[0m\n");
        return 1;
    }
}
