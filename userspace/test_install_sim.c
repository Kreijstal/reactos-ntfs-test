/*
 * Simulate the bootcd install: format, create directories, create files
 * with real data, then verify the INDX blocks are all valid.
 *
 * This exercises the FULL write path: NtfsCreateFileRecord (MFT allocation,
 * $STANDARD_INFORMATION, $FILE_NAME, $DATA), NtfsAddFilenameToDirectory
 * (B-tree insert/split), and SetAttributeDataLength + WriteAttribute
 * (cluster allocation, data run encoding).
 *
 * Usage: ./test_install_sim [num_files]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ntfs.h"

/* ---- Stubs ---- */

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

ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION DeviceExt, PFILE_RECORD_HEADER FileRecord,
                          PCWSTR Stream, ULONG StreamLength, PULONGLONG AllocatedSize)
{ if (AllocatedSize) *AllocatedSize = 0; return 0; }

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

    printf("  BytesPerCluster=%u BytesPerFileRecord=%u BytesPerIndexRecord=%u\n",
           Vcb->NtfsInfo.BytesPerCluster, Vcb->NtfsInfo.BytesPerFileRecord, Vcb->NtfsInfo.BytesPerIndexRecord);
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

    /* Mount always creates the volume FCB (MFTIndex 0); IncreaseMftSize
     * updates the $MFT record through it. */
    static NTFS_FCB VolumeFcb;
    memset(&VolumeFcb, 0, sizeof(VolumeFcb));
    VolumeFcb.MFTIndex = NTFS_FILE_MFT;
    Vcb->VolumeFcb = (struct _FCB *)&VolumeFcb;
    return STATUS_SUCCESS;
}

/* ---- Helpers to simulate file creation ---- */

static NTSTATUS CreateFileInDirectory(PDEVICE_EXTENSION Vcb,
                                       ULONGLONG DirMftIndex,
                                       const char *asciiName,
                                       const PUCHAR FileData,
                                       ULONG FileDataLen)
{
    NTSTATUS Status;
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_RECORD NextAttr;
    WCHAR wname[256];
    ULONG nameLen;
    PFILENAME_ATTRIBUTE fnAttr;
    ULONG fnSize;
    ULONGLONG FileMftIndex;
    int j;

    /* Convert name to WCHAR */
    nameLen = strlen(asciiName);
    if (nameLen > 255) nameLen = 255;
    for (j = 0; j < (int)nameLen; j++)
        wname[j] = (WCHAR)(unsigned char)asciiName[j];
    wname[nameLen] = 0;

    /* Build $FILE_NAME attribute */
    fnSize = FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + nameLen * sizeof(WCHAR);
    fnAttr = (PFILENAME_ATTRIBUTE)calloc(1, fnSize);
    if (!fnAttr) return STATUS_INSUFFICIENT_RESOURCES;
    fnAttr->DirectoryFileReferenceNumber = DirMftIndex;
    fnAttr->NameLength = nameLen;
    fnAttr->NameType = NTFS_FILE_NAME_WIN32;
    memcpy(fnAttr->Name, wname, nameLen * sizeof(WCHAR));

    /* Create empty file record with $STANDARD_INFORMATION, $FILE_NAME, $DATA */
    FileRecord = NtfsCreateEmptyFileRecord(Vcb);
    if (!FileRecord) { free(fnAttr); return STATUS_INSUFFICIENT_RESOURCES; }

    /* Add $STANDARD_INFORMATION */
    NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FileRecord + FileRecord->AttributeOffset);
    AddStandardInformation(FileRecord, NextAttr);
    NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)NextAttr + NextAttr->Length);

    /* Add $FILE_NAME using the same layout as AddFileName in create.c */
    {
        ULONG ResidentHeaderLength = FIELD_OFFSET(NTFS_ATTR_RECORD, Resident.Reserved) + sizeof(UCHAR);
        ULONG attrLen = ALIGN_UP_BY(ResidentHeaderLength + fnSize, ATTR_RECORD_ALIGNMENT);
        NextAttr->Type = AttributeFileName;
        NextAttr->Instance = FileRecord->NextAttributeNumber++;
        NextAttr->Length = attrLen;
        NextAttr->IsNonResident = FALSE;
        NextAttr->NameLength = 0;
        NextAttr->NameOffset = 0;
        NextAttr->Resident.ValueLength = fnSize;
        NextAttr->Resident.ValueOffset = ResidentHeaderLength;
        NextAttr->Resident.Flags = RA_INDEXED;
        RtlCopyMemory((PUCHAR)NextAttr + ResidentHeaderLength, fnAttr, fnSize);
        /* Advance and set end markers */
        FileRecord->BytesInUse += attrLen;
        NextAttr = (PNTFS_ATTR_RECORD)((ULONG_PTR)NextAttr + attrLen);
        NextAttr->Type = AttributeEnd;
        NextAttr->Length = FILE_RECORD_END;
    }

    /* Add empty $DATA attribute */
    AddData(FileRecord, NextAttr);

    /* Store in MFT */
    Status = AddNewMftEntry(FileRecord, Vcb, &FileMftIndex, TRUE);
    if (!NT_SUCCESS(Status))
    {
        free(fnAttr);
        free(FileRecord);
        return Status;
    }

    /* Add to directory index */
    {
        ULONGLONG FileRef = FileMftIndex + ((ULONGLONG)FileRecord->SequenceNumber << 48);
        Status = NtfsAddFilenameToDirectory(Vcb, DirMftIndex, FileRef, fnAttr, FALSE);
    }
    free(fnAttr);

    if (!NT_SUCCESS(Status))
    {
        free(FileRecord);
        return Status;
    }

    /* Write file data if provided */
    if (FileData && FileDataLen > 0)
    {
        PNTFS_ATTR_CONTEXT DataCtx;
        ULONG DataAttrOffset;
        LARGE_INTEGER DataSize;
        ULONG Written;

        /* Re-read the file record (AddNewMftEntry wrote it) */
        Status = ReadFileRecord(Vcb, FileMftIndex, FileRecord);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

        Status = FindAttribute(Vcb, FileRecord, AttributeData, L"", 0, &DataCtx, &DataAttrOffset);
        if (!NT_SUCCESS(Status)) { free(FileRecord); return Status; }

        /* Grow $DATA to fit — use SetNonResidentAttributeDataLength directly
         * since SetAttributeDataLength needs Fcb which we don't have */
        DataSize.QuadPart = FileDataLen;
        if (DataCtx->pRecord->IsNonResident)
        {
            Status = SetNonResidentAttributeDataLength(Vcb, DataCtx,
                                                        DataAttrOffset, FileRecord, &DataSize);
        }
        else
        {
            Status = SetResidentAttributeDataLength(Vcb, DataCtx,
                                                     DataAttrOffset, FileRecord, &DataSize);
        }
        if (!NT_SUCCESS(Status))
        {
            ReleaseAttributeContext(DataCtx);
            free(FileRecord);
            return Status;
        }

        /* Write the data */
        Status = WriteAttribute(Vcb, DataCtx, 0, FileData, FileDataLen, &Written, FileRecord);
        ReleaseAttributeContext(DataCtx);
    }

    free(FileRecord);
    return Status;
}

/* ---- Verify INDX integrity ---- */

static int VerifyIndexBlocks(PDEVICE_EXTENSION Vcb, ULONGLONG DirMftIndex)
{
    PFILE_RECORD_HEADER DirRecord;
    PNTFS_ATTR_CONTEXT IdxAllocCtx;
    ULONG IdxAllocOffset;
    ULONGLONG DataSize;
    ULONG IndexBlockSize = Vcb->NtfsInfo.BytesPerIndexRecord;
    ULONG NumBlocks;
    ULONG ValidBlocks = 0, CorruptBlocks = 0;
    PUCHAR Buffer;
    NTSTATUS Status;
    ULONG i;

    DirRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    Status = ReadFileRecord(Vcb, DirMftIndex, DirRecord);
    if (!NT_SUCCESS(Status)) { free(DirRecord); return -1; }

    Status = FindAttribute(Vcb, DirRecord, AttributeIndexAllocation, L"$I30", 4, &IdxAllocCtx, &IdxAllocOffset);
    if (!NT_SUCCESS(Status))
    {
        /* No INDEX_ALLOCATION — small directory, that's fine */
        free(DirRecord);
        return 0;
    }

    DataSize = AttributeDataLength(IdxAllocCtx->pRecord);
    NumBlocks = (ULONG)(DataSize / IndexBlockSize);

    Buffer = (PUCHAR)malloc(IndexBlockSize);
    for (i = 0; i < NumBlocks; i++)
    {
        ULONG BytesRead = ReadAttribute(Vcb, IdxAllocCtx, (ULONGLONG)i * IndexBlockSize, (PCHAR)Buffer, IndexBlockSize);
        if (BytesRead != IndexBlockSize)
        {
            printf("    VCN %u: read failed (%u of %u)\n", i, BytesRead, IndexBlockSize);
            CorruptBlocks++;
            continue;
        }

        if (Buffer[0] == 'I' && Buffer[1] == 'N' && Buffer[2] == 'D' && Buffer[3] == 'X')
        {
            ValidBlocks++;
        }
        else
        {
            printf("    VCN %u: bad sig %02x%02x%02x%02x\n", i, Buffer[0], Buffer[1], Buffer[2], Buffer[3]);
            CorruptBlocks++;
        }
    }

    free(Buffer);
    ReleaseAttributeContext(IdxAllocCtx);
    free(DirRecord);

    printf("  MFT %I64u: %u INDX blocks, %u valid, %u corrupt\n",
           DirMftIndex, NumBlocks, ValidBlocks, CorruptBlocks);

    return CorruptBlocks;
}

/* ---- Main ---- */

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    int num_files = 700;
    int i;
    int create_failures = 0;
    const char *imgpath = "/tmp/test_install.img";

    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    if (argc >= 2) num_files = atoi(argv[1]);
    if (num_files < 1) num_files = 700;

    printf("=== Install Simulation Test (%d files) ===\n", num_files);

    /* Create and format image */
    printf("Creating 128MB NTFS image...\n");
    if (system("dd if=/dev/urandom of=/tmp/test_install.img bs=1M count=128 status=none 2>/dev/null && "
               "mkntfs -F -s 512 -c 4096 -L InstallTest /tmp/test_install.img >/dev/null 2>&1") != 0)
    {
        /* urandom might be slow; use /dev/zero with 0x3F fill */
        if (system("dd if=/dev/zero of=/tmp/test_install.img bs=1M count=128 status=none 2>/dev/null && "
                   "mkntfs -F -s 512 -c 4096 -L InstallTest /tmp/test_install.img >/dev/null 2>&1") != 0)
        {
            fprintf(stderr, "Failed to create test image\n");
            return 1;
        }
    }

    g_disk_fd = open(imgpath, O_RDWR);
    if (g_disk_fd < 0) { perror("open"); return 1; }

    memset(&Vcb, 0, sizeof(Vcb));
    NtfsTestInitVcbResources(&Vcb);
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "InitVcb failed: 0x%x\n", (unsigned)Status); return 1; }

    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "SetupMft failed: 0x%x\n", (unsigned)Status); return 1; }
    /* The driver's cluster allocator works on the volume bitmap that the
     * mount (NtfsMountVolume) loads into memory */
    Status = NtfsLoadVolumeBitmap(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "NtfsLoadVolumeBitmap failed: 0x%x\n", (unsigned)Status); return 1; }

    printf("Creating %d files in root directory...\n", num_files);

    /* Copy real files from the build directory into the NTFS image.
     * Read each file from the host filesystem and write it to the NTFS image
     * using the driver's CreateFile + WriteAttribute path. */
    {
        const char *build_dir = getenv("REACTOS_BUILD");
        char manifest_path[512];
        FILE *manifest;

        if (!build_dir) build_dir = "../reactos/build";
        snprintf(manifest_path, sizeof(manifest_path), "%s/boot/bootcd.Debug.lst", build_dir);
        manifest = fopen(manifest_path, "r");
        if (!manifest)
        {
            fprintf(stderr, "Cannot open %s, falling back to synthetic files\n", manifest_path);
            manifest = NULL;
        }

        /* If we have a manifest, copy real files. Otherwise use synthetic data. */
        if (manifest)
        {
            char line[1024];
            i = 0;
            while (fgets(line, sizeof(line), manifest) && i < num_files)
            {
                char *eq, *target, *source, *slash, *fname;
                struct stat st;
                PUCHAR filedata;
                int fd;
                ULONG fsize;

                /* Parse "target=source" lines */
                eq = strchr(line, '=');
                if (!eq) continue;
                *eq = 0;
                target = line;
                source = eq + 1;
                /* Trim newline */
                source[strcspn(source, "\r\n")] = 0;

                /* Skip non-reactos entries */
                if (strncmp(target, "reactos/", 8) != 0) continue;

                /* Extract just the filename */
                slash = strrchr(target, '/');
                fname = slash ? slash + 1 : target;

                /* Read the source file */
                if (stat(source, &st) != 0 || st.st_size == 0 || st.st_size > 16*1024*1024)
                    continue;

                fsize = (ULONG)st.st_size;
                filedata = (PUCHAR)malloc(fsize);
                if (!filedata) continue;

                fd = open(source, O_RDONLY);
                if (fd < 0) { free(filedata); continue; }
                if (read(fd, filedata, fsize) != (ssize_t)fsize)
                {
                    close(fd);
                    free(filedata);
                    continue;
                }
                close(fd);

                Status = CreateFileInDirectory(&Vcb, NTFS_FILE_ROOT, fname, filedata, fsize);
                free(filedata);

                if (!NT_SUCCESS(Status))
                {
                    fprintf(stderr, "  FAIL: CreateFile('%s') = 0x%x\n", fname, (unsigned)Status);
                    create_failures++;
                    if (create_failures > 3) break;
                }
                else if ((i + 1) % 20 == 0)
                {
                    printf("  Created %d files (last: %s, %u bytes)...\n", i + 1, fname, fsize);
                }
                i++;
            }
            num_files = i;
            fclose(manifest);
        }
        else
        {
            /* Fallback: synthetic files */
            for (i = 0; i < num_files; i++)
            {
                char name[64];
                UCHAR data[4096];
                ULONG dataLen;
                snprintf(name, sizeof(name), "file_%04d.dll", i);
                dataLen = 512 + (i % 3584);
                memset(data, 'A' + (i % 26), dataLen);

                        Status = CreateFileInDirectory(&Vcb, NTFS_FILE_ROOT, name, data, dataLen);
                if (!NT_SUCCESS(Status))
                {
                    fprintf(stderr, "  FAIL: CreateFile('%s') = 0x%x\n", name, (unsigned)Status);
                    create_failures++;
                    if (create_failures > 3) break;
                }
                else if ((i + 1) % 100 == 0)
                {
                    printf("  Created %d files...\n", i + 1);
                }
            }
        }
    }

    if (create_failures > 0)
    {
        printf("FAILED: %d file creation failures\n", create_failures);
        close(g_disk_fd);
        return 1;
    }

    printf("All %d files created. Verifying INDX integrity...\n", num_files);

    /* Verify the root directory's INDX blocks */
    int corrupt = VerifyIndexBlocks(&Vcb, NTFS_FILE_ROOT);

    /* ---- Simulate reboot: tear down everything, reopen from scratch ---- */
    printf("\n=== Simulating reboot (closing fd, re-init from disk) ===\n");

    /* Free cached MFT state */
    if (Vcb.MFTContext)
        ReleaseAttributeContext(Vcb.MFTContext);
    if (Vcb.MasterFileTable)
        free(Vcb.MasterFileTable);
    NtfsFreeVolumeBitmap(&Vcb);

    /* Close and sync */
    fsync(g_disk_fd);
    close(g_disk_fd);
    g_disk_fd = -1;

    /* Zero everything — no in-memory state survives */
    memset(&Vcb, 0, sizeof(Vcb));
    NtfsTestInitVcbResources(&Vcb);
    memset(&_NtfsGlobalDataStorage, 0, sizeof(_NtfsGlobalDataStorage));
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    /* Reopen the image fresh */
    g_disk_fd = open(imgpath, O_RDONLY);
    if (g_disk_fd < 0) { perror("reopen"); return 1; }

    Status = InitVcb(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "Re-InitVcb failed: 0x%x\n", (unsigned)Status); return 1; }

    Status = SetupMft(&Vcb);
    if (!NT_SUCCESS(Status)) { fprintf(stderr, "Re-SetupMft failed: 0x%x\n", (unsigned)Status); return 1; }

    printf("Cold-boot Vcb ready. Running lookups...\n");

    /* Also verify via NtfsFindMftRecord lookups */
    int lookup_failures = 0;
    for (i = 0; i < num_files; i++)
    {
        char ascii[64];
        WCHAR wname[64];
        UNICODE_STRING searchName;
        ULONG firstEntry = 0;
        ULONGLONG foundMft = 0;
        int j, len;

        snprintf(ascii, sizeof(ascii), "file_%04d.dll", i);
        len = strlen(ascii);
        for (j = 0; j < len; j++) wname[j] = (WCHAR)ascii[j];
        wname[len] = 0;

        searchName.Buffer = wname;
        searchName.Length = len * sizeof(WCHAR);
        searchName.MaximumLength = searchName.Length;

        Status = NtfsFindMftRecord(&Vcb, NTFS_FILE_ROOT, &searchName, &firstEntry, FALSE, FALSE, &foundMft);
        if (!NT_SUCCESS(Status))
        {
            printf("  LOOKUP FAIL [%d] %s: 0x%x\n", i, ascii, (unsigned)Status);
            lookup_failures++;
        }
    }

    printf("\n=== Results ===\n");
    printf("Files created: %d\n", num_files);
    printf("INDX corrupt blocks: %d\n", corrupt);
    printf("Lookup failures (cold boot): %d / %d\n", lookup_failures, num_files);

    if (corrupt == 0 && lookup_failures == 0)
        printf("PASS\n");
    else
        printf("FAIL\n");

    close(g_disk_fd);
    return (corrupt > 0 || lookup_failures > 0) ? 1 : 0;
}
