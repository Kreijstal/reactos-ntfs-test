/*
 * Userspace test harness for the ReactOS NTFS driver.
 * Compiles the actual driver parsing code (mft.c, attrib.c, btree.c, fcb.c)
 * against a mock kernel API layer, reading from a real NTFS disk image.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* The mock header is injected via -include ntfs_mock.h */
#include "ntfs.h"

/* Stubs for functions in driver files we don't compile */
PFILE_RECORD_HEADER NtfsCreateEmptyFileRecord(PDEVICE_EXTENSION Vcb)
{
    return (PFILE_RECORD_HEADER)calloc(1, Vcb->NtfsInfo.BytesPerFileRecord);
}

NTSTATUS NtfsReadSectors(IN PDEVICE_OBJECT DevObj, IN ULONG DiskSector,
                         IN ULONG SectorCount, IN ULONG SectorSize,
                         IN OUT PUCHAR Buffer, IN BOOLEAN Override)
{
    return NtfsReadDisk(DevObj, (LONGLONG)DiskSector * SectorSize,
                        SectorCount * SectorSize, SectorSize, Buffer, Override);
}

/* Global disk image file descriptor */
static int g_disk_fd = -1;
static int g_readonly = 1;  /* default read-only */

/* Stubs for cluster allocation (in fsctl.c) */
NTSTATUS NtfsAllocateClusters(PDEVICE_EXTENSION DeviceExt, ULONG FirstDesiredCluster,
                              ULONG DesiredClusters, PULONG FirstAssignedCluster,
                              PULONG AssignedClusters)
{
    return STATUS_NOT_IMPLEMENTED;
}


ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION DeviceExt, PFILE_RECORD_HEADER FileRecord,
                          PCWSTR Stream, ULONG StreamLength, PULONGLONG AllocatedSize)
{
    if (AllocatedSize) *AllocatedSize = 0;
    return 0;
}

ULONGLONG NtfsGetFreeClusters(PDEVICE_EXTENSION DeviceExt)
{
    return 0;
}

/* Implementation of NtfsWriteDisk */
NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject,
                       LONGLONG StartingOffset,
                       ULONG Length,
                       ULONG SectorSize,
                       const PUCHAR Buffer)
{
    ssize_t written;
    (void)DeviceObject; (void)SectorSize;
    if (g_disk_fd < 0 || g_readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;
    written = pwrite(g_disk_fd, Buffer, Length, StartingOffset);
    if (written < 0) return STATUS_UNSUCCESSFUL;
    if ((ULONG)written < Length) return STATUS_UNSUCCESSFUL;
    return STATUS_SUCCESS;
}

/* Implementation of NtfsReadDisk - reads from the image file */
NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject,
                      LONGLONG StartingOffset,
                      ULONG Length,
                      ULONG SectorSize,
                      PUCHAR Buffer,
                      BOOLEAN Override)
{
    ssize_t bytesRead;

    (void)DeviceObject;
    (void)SectorSize;
    (void)Override;

    if (g_disk_fd < 0)
        return STATUS_UNSUCCESSFUL;

    bytesRead = pread(g_disk_fd, Buffer, Length, StartingOffset);
    if (bytesRead < 0)
        return STATUS_UNSUCCESSFUL;
    if ((ULONG)bytesRead < Length)
        return STATUS_END_OF_FILE;

    return STATUS_SUCCESS;
}

/* NTFS_GLOBAL_DATA - referenced by some driver code */
static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

/*
 * Parse the NTFS boot sector and initialize the DEVICE_EXTENSION
 */
static NTSTATUS InitVcbFromBootSector(PDEVICE_EXTENSION Vcb)
{
    BOOT_SECTOR BootSector;
    NTSTATUS Status;

    Status = NtfsReadDisk(NULL, 0, sizeof(BootSector), 512, (PUCHAR)&BootSector, FALSE);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "Failed to read boot sector\n");
        return Status;
    }

    /* Verify NTFS signature */
    if (memcmp(BootSector.OEMID, "NTFS    ", 8) != 0)
    {
        fprintf(stderr, "Not an NTFS volume (OEM ID: %.8s)\n", BootSector.OEMID);
        return STATUS_UNSUCCESSFUL;
    }

    /* Fill in NTFS_INFO from boot sector */
    Vcb->NtfsInfo.BytesPerSector = BootSector.BPB.BytesPerSector;
    Vcb->NtfsInfo.SectorsPerCluster = BootSector.BPB.SectorsPerCluster;
    Vcb->NtfsInfo.BytesPerCluster = Vcb->NtfsInfo.BytesPerSector * Vcb->NtfsInfo.SectorsPerCluster;
    Vcb->NtfsInfo.SectorCount = BootSector.EBPB.SectorCount;
    Vcb->NtfsInfo.ClusterCount = Vcb->NtfsInfo.SectorCount / Vcb->NtfsInfo.SectorsPerCluster;

    Vcb->NtfsInfo.MftStart.QuadPart = BootSector.EBPB.MftLocation * Vcb->NtfsInfo.BytesPerCluster;
    Vcb->NtfsInfo.MftMirrStart.QuadPart = BootSector.EBPB.MftMirrLocation * Vcb->NtfsInfo.BytesPerCluster;

    if (BootSector.EBPB.ClustersPerMftRecord > 0)
        Vcb->NtfsInfo.BytesPerFileRecord = BootSector.EBPB.ClustersPerMftRecord * Vcb->NtfsInfo.BytesPerCluster;
    else
        Vcb->NtfsInfo.BytesPerFileRecord = 1 << (-BootSector.EBPB.ClustersPerMftRecord);

    if (BootSector.EBPB.ClustersPerIndexRecord > 0)
        Vcb->NtfsInfo.BytesPerIndexRecord = BootSector.EBPB.ClustersPerIndexRecord * Vcb->NtfsInfo.BytesPerCluster;
    else
        Vcb->NtfsInfo.BytesPerIndexRecord = 1 << (-BootSector.EBPB.ClustersPerIndexRecord);

    Vcb->NtfsInfo.SerialNumber = BootSector.EBPB.SerialNumber;

    printf("NTFS Volume Info:\n");
    printf("  Bytes/Sector:       %u\n", Vcb->NtfsInfo.BytesPerSector);
    printf("  Sectors/Cluster:    %u\n", Vcb->NtfsInfo.SectorsPerCluster);
    printf("  Bytes/Cluster:      %u\n", Vcb->NtfsInfo.BytesPerCluster);
    printf("  Total Sectors:      %llu\n", (unsigned long long)Vcb->NtfsInfo.SectorCount);
    printf("  MFT Start:          0x%llx\n", (unsigned long long)Vcb->NtfsInfo.MftStart.QuadPart);
    printf("  Bytes/FileRecord:   %u\n", Vcb->NtfsInfo.BytesPerFileRecord);
    printf("  Bytes/IndexRecord:  %u\n", Vcb->NtfsInfo.BytesPerIndexRecord);
    printf("  Serial:             0x%llx\n", (unsigned long long)Vcb->NtfsInfo.SerialNumber);

    return STATUS_SUCCESS;
}

/*
 * Read and dump an MFT file record
 */
static NTSTATUS TestReadMftRecord(PDEVICE_EXTENSION Vcb, ULONGLONG Index)
{
    PFILE_RECORD_HEADER FileRecord;
    NTSTATUS Status;

    FileRecord = (PFILE_RECORD_HEADER)malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    if (!FileRecord) return STATUS_NO_MEMORY;

    /* Read the MFT record directly (before MFTContext is set up) */
    LONGLONG Offset = Vcb->NtfsInfo.MftStart.QuadPart + Index * Vcb->NtfsInfo.BytesPerFileRecord;
    Status = NtfsReadDisk(NULL, Offset, Vcb->NtfsInfo.BytesPerFileRecord, 512, (PUCHAR)FileRecord, FALSE);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "  Failed to read MFT record %llu\n", (unsigned long long)Index);
        free(FileRecord);
        return Status;
    }

    /* Check FILE signature */
    if (FileRecord->Ntfs.Type != NRH_FILE_TYPE)
    {
        printf("  MFT[%llu]: Invalid magic 0x%08x (expected 0x%08x)\n",
               (unsigned long long)Index, FileRecord->Ntfs.Type, NRH_FILE_TYPE);
        free(FileRecord);
        return STATUS_UNSUCCESSFUL;
    }

    printf("  MFT[%llu]: Flags=0x%04x, SeqNo=%u, HardLinks=%u, AttrOffset=%u, UsedSize=%u\n",
           (unsigned long long)Index,
           FileRecord->Flags,
           FileRecord->SequenceNumber,
           FileRecord->LinkCount,
           FileRecord->AttributeOffset,
           FileRecord->BytesInUse);

    /* Walk attributes */
    PNTFS_ATTR_RECORD Attr = (PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + FileRecord->AttributeOffset);
    while ((PUCHAR)Attr < (PUCHAR)FileRecord + FileRecord->BytesInUse)
    {
        if (Attr->Type == AttributeEnd || Attr->Type == 0)
            break;
        if (Attr->Length == 0)
            break;

        printf("    Attr: Type=0x%x, NonResident=%u, Length=%u",
               Attr->Type, Attr->IsNonResident, Attr->Length);

        if (Attr->Type == AttributeFileName && !Attr->IsNonResident)
        {
            PFILENAME_ATTRIBUTE FnAttr = (PFILENAME_ATTRIBUTE)((PUCHAR)Attr + Attr->Resident.ValueOffset);
            /* Print UTF-16 name as ASCII (good enough for test output) */
            printf(", Name=\"");
            for (int k = 0; k < FnAttr->NameLength; k++)
                printf("%c", FnAttr->Name[k] < 128 ? (char)FnAttr->Name[k] : '?');
            printf("\"");
        }

        printf("\n");
        Attr = (PNTFS_ATTR_RECORD)((PUCHAR)Attr + Attr->Length);
    }

    free(FileRecord);
    return STATUS_SUCCESS;
}

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTSTATUS Status;
    int i;

    if (argc < 2)
    {
        fprintf(stderr, "Usage: %s <ntfs-image.img> [mft-index...]\n", argv[0]);
        return 1;
    }

    g_disk_fd = open(argv[1], O_RDONLY);
    if (g_disk_fd < 0)
    {
        perror("open");
        return 1;
    }

    memset(&Vcb, 0, sizeof(Vcb));
    memset(&NtfsGlobalData, 0, sizeof(NtfsGlobalData));

    /* Initialize lookaside lists */
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, 1024, 0, 0);

    Status = InitVcbFromBootSector(&Vcb);
    if (!NT_SUCCESS(Status))
    {
        close(g_disk_fd);
        return 1;
    }

    printf("\nReading MFT records:\n");

    if (argc > 2)
    {
        /* Read specific MFT indices */
        for (i = 2; i < argc; i++)
        {
            ULONGLONG idx = strtoull(argv[i], NULL, 0);
            TestReadMftRecord(&Vcb, idx);
        }
    }
    else
    {
        /* Read first 16 MFT records (system files) */
        for (i = 0; i < 16; i++)
        {
            TestReadMftRecord(&Vcb, i);
        }
    }

    close(g_disk_fd);
    printf("\nDone.\n");
    return 0;
}
