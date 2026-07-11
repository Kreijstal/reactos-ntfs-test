/*
 * Userspace reproducer for the InternalSetResidentAttributeLength hang.
 *
 * Constructs a file record mimicking MFT record 156 (AHKAppTests.cmd)
 * with $STANDARD_INFORMATION, $FILE_NAME, and a 0-length resident $DATA,
 * then calls InternalSetResidentAttributeLength to grow $DATA to 548 bytes.
 *
 * This exercises the exact code path that hangs during ReactOS installation
 * when the first small file (548 bytes) is written without triggering the
 * non-resident conversion path.
 *
 * Build:  make test-resident-grow
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

/* The mock header is injected via -include ntfs_mock.h */
#include "ntfs.h"

/* Stubs for functions in driver files we don't compile */
PFILE_RECORD_HEADER NtfsCreateEmptyFileRecord(PDEVICE_EXTENSION Vcb)
{
    return (PFILE_RECORD_HEADER)calloc(1, Vcb->NtfsInfo.BytesPerFileRecord);
}

/* Disk I/O stubs - not needed for this test */
NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject,
                      LONGLONG StartingOffset,
                      ULONG Length,
                      ULONG SectorSize,
                      PUCHAR Buffer,
                      BOOLEAN Override)
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DeviceObject,
                       LONGLONG StartingOffset,
                       ULONG Length,
                       ULONG SectorSize,
                       const PUCHAR Buffer)
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS NtfsReadSectors(IN PDEVICE_OBJECT DevObj, IN ULONG DiskSector,
                         IN ULONG SectorCount, IN ULONG SectorSize,
                         IN OUT PUCHAR Buffer, IN BOOLEAN Override)
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS NtfsReadDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, PUCHAR Buf)
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS NtfsWriteDiskCached(PDEVICE_EXTENSION Vcb, LONGLONG Off, ULONG Len, const PUCHAR Buf)
{
    return STATUS_NOT_IMPLEMENTED;
}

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

static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

/* Timeout handler to detect infinite loops */
static volatile int timed_out = 0;
static void alarm_handler(int sig)
{
    (void)sig;
    timed_out = 1;
    fprintf(stderr, "\n*** TIMEOUT: InternalSetResidentAttributeLength appears to hang! ***\n");
    fprintf(stderr, "*** This reproduces the installation deadlock. ***\n");
    exit(2);
}

/*
 * Build a realistic file record with:
 *   - FILE_RECORD_HEADER
 *   - $STANDARD_INFORMATION (type 0x10), resident, 48 bytes of data
 *   - $FILE_NAME (type 0x30), resident, ~104 bytes of data
 *   - $DATA (type 0x80), resident, 0 bytes of data (newly created file)
 *   - AttributeEnd marker
 *
 * Returns the offset of the $DATA attribute.
 */
static ULONG BuildFileRecord(PFILE_RECORD_HEADER FileRecord, ULONG BytesPerFileRecord)
{
    ULONG offset;
    PNTFS_ATTR_RECORD attr;
    ULONG valueOffset;
    ULONG attrLen;
    ULONG dataAttrOffset;

    memset(FileRecord, 0, BytesPerFileRecord);

    /* FILE_RECORD_HEADER */
    FileRecord->Ntfs.Type = NRH_FILE_TYPE;  /* 'FILE' */
    FileRecord->Ntfs.UsaOffset = 0x30;      /* typical */
    FileRecord->Ntfs.UsaCount = (USHORT)(BytesPerFileRecord / 512 + 1);
    FileRecord->Ntfs.Lsn = 0;
    FileRecord->SequenceNumber = 1;
    FileRecord->LinkCount = 1;
    FileRecord->AttributeOffset = 0x38;     /* typical for 1024-byte records */
    FileRecord->Flags = FRH_IN_USE;
    FileRecord->BytesAllocated = BytesPerFileRecord;
    FileRecord->NextAttributeNumber = 0;
    FileRecord->MFTRecordNumber = 156;

    offset = FileRecord->AttributeOffset;

    /* ---------- $STANDARD_INFORMATION (type 0x10) ---------- */
    attr = (PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + offset);
    valueOffset = 0x18;  /* standard resident header size */
    attrLen = ALIGN_UP_BY(sizeof(STANDARD_INFORMATION) + valueOffset, ATTR_RECORD_ALIGNMENT);

    attr->Type = AttributeStandardInformation;
    attr->Length = attrLen;
    attr->IsNonResident = 0;
    attr->NameLength = 0;
    attr->NameOffset = valueOffset;
    attr->Flags = 0;
    attr->Instance = FileRecord->NextAttributeNumber++;
    attr->Resident.ValueLength = sizeof(STANDARD_INFORMATION);
    attr->Resident.ValueOffset = valueOffset;
    attr->Resident.Flags = 0;

    offset += attrLen;

    /* ---------- $FILE_NAME (type 0x30) ---------- */
    attr = (PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + offset);
    valueOffset = 0x18;
    /* FILENAME_ATTRIBUTE base size + name "AHKAppTests.cmd" (15 chars * 2 bytes) */
    {
        ULONG fnBaseSize = FIELD_OFFSET(FILENAME_ATTRIBUTE, Name);
        ULONG nameBytes = 15 * sizeof(WCHAR);
        ULONG fnDataSize = fnBaseSize + nameBytes;

        attrLen = ALIGN_UP_BY(fnDataSize + valueOffset, ATTR_RECORD_ALIGNMENT);

        attr->Type = AttributeFileName;
        attr->Length = attrLen;
        attr->IsNonResident = 0;
        attr->NameLength = 0;
        attr->NameOffset = valueOffset;
        attr->Flags = 0;
        attr->Instance = FileRecord->NextAttributeNumber++;
        attr->Resident.ValueLength = fnDataSize;
        attr->Resident.ValueOffset = valueOffset;
        attr->Resident.Flags = RA_INDEXED;

        /* Fill in the filename attribute data */
        PFILENAME_ATTRIBUTE fn = (PFILENAME_ATTRIBUTE)((PUCHAR)attr + valueOffset);
        fn->DirectoryFileReferenceNumber = 5;  /* root directory */
        fn->NameLength = 15;
        fn->NameType = NTFS_FILE_NAME_WIN32_AND_DOS;
        /* "AHKAppTests.cmd" as UTF-16LE */
        static const WCHAR name[] = { 'A','H','K','A','p','p','T','e','s','t','s','.','c','m','d' };
        memcpy(fn->Name, name, sizeof(name));
    }

    offset += attrLen;

    /* ---------- $DATA (type 0x80) ---------- */
    dataAttrOffset = offset;
    attr = (PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + offset);
    valueOffset = FIELD_OFFSET(NTFS_ATTR_RECORD, Resident.Reserved) + sizeof(UCHAR);  /* 0x18 */
    attrLen = ALIGN_UP_BY(valueOffset, ATTR_RECORD_ALIGNMENT);  /* 0x18 = 24 */

    attr->Type = AttributeData;
    attr->Length = attrLen;
    attr->IsNonResident = 0;
    attr->NameLength = 0;
    attr->NameOffset = valueOffset;
    attr->Flags = 0;
    attr->Instance = FileRecord->NextAttributeNumber++;
    attr->Resident.ValueLength = 0;  /* empty data for new file */
    attr->Resident.ValueOffset = valueOffset;
    attr->Resident.Flags = 0;

    offset += attrLen;

    /* ---------- AttributeEnd marker ---------- */
    attr = (PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + offset);
    attr->Type = AttributeEnd;
    attr->Length = FILE_RECORD_END;

    /* Update BytesInUse */
    FileRecord->BytesInUse = offset + sizeof(ULONG) * 2;

    printf("File record layout:\n");
    printf("  Header:           0x00 - 0x%02x\n", FileRecord->AttributeOffset - 1);
    printf("  $STD_INFO:        0x%02x (len=%u)\n", FileRecord->AttributeOffset,
           ((PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + FileRecord->AttributeOffset))->Length);
    printf("  $FILE_NAME:       0x%02lx (len=%u)\n",
           (unsigned long)(FileRecord->AttributeOffset +
            ((PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + FileRecord->AttributeOffset))->Length),
           ((PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + FileRecord->AttributeOffset +
            ((PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + FileRecord->AttributeOffset))->Length))->Length);
    printf("  $DATA:            0x%02x (len=%u, ValueLength=%u)\n", dataAttrOffset,
           ((PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + dataAttrOffset))->Length,
           ((PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + dataAttrOffset))->Resident.ValueLength);
    printf("  AttributeEnd:     0x%02x\n", offset);
    printf("  BytesInUse:       %u / %u\n", FileRecord->BytesInUse, BytesPerFileRecord);

    return dataAttrOffset;
}

static void DumpFileRecord(PUCHAR Record, ULONG Size)
{
    PNTFS_ATTR_RECORD attr = (PNTFS_ATTR_RECORD)(Record +
        ((PFILE_RECORD_HEADER)Record)->AttributeOffset);
    int i = 0;
    printf("  Post-operation attribute walk:\n");
    while ((PUCHAR)attr < Record + Size)
    {
        if (attr->Type == AttributeEnd)
        {
            printf("    [%d] AttributeEnd at offset 0x%lx\n", i,
                   (unsigned long)((PUCHAR)attr - Record));
            break;
        }
        if (attr->Length == 0)
        {
            printf("    [%d] ZERO LENGTH ATTR at offset 0x%lx (Type=0x%x) - CORRUPT!\n",
                   i, (unsigned long)((PUCHAR)attr - Record), attr->Type);
            break;
        }
        printf("    [%d] Type=0x%02x  Offset=0x%lx  Length=%u",
               i, attr->Type, (unsigned long)((PUCHAR)attr - Record), attr->Length);
        if (!attr->IsNonResident)
            printf("  ValueLength=%u  ValueOffset=%u",
                   attr->Resident.ValueLength, attr->Resident.ValueOffset);
        printf("\n");
        attr = (PNTFS_ATTR_RECORD)((PUCHAR)attr + attr->Length);
        i++;
    }
}

int main(int argc, char *argv[])
{
    DEVICE_EXTENSION Vcb;
    NTFS_ATTR_CONTEXT AttrContext;
    PFILE_RECORD_HEADER FileRecord;
    PNTFS_ATTR_RECORD DataAttr;
    ULONG DataAttrOffset;
    NTSTATUS Status;

    const ULONG BytesPerFileRecord = 1024;
    const ULONG DataSize = 548;  /* the exact size that triggers the hang */

    (void)argc; (void)argv;

    printf("=== InternalSetResidentAttributeLength Reproducer ===\n\n");

    /* Set up the VCB */
    memset(&Vcb, 0, sizeof(Vcb));
    Vcb.NtfsInfo.BytesPerSector = 512;
    Vcb.NtfsInfo.SectorsPerCluster = 8;
    Vcb.NtfsInfo.BytesPerCluster = 4096;
    Vcb.NtfsInfo.BytesPerFileRecord = BytesPerFileRecord;
    Vcb.NtfsInfo.BytesPerIndexRecord = 4096;
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList, NULL, NULL, 0, BytesPerFileRecord, 0, 0);

    /* Allocate and build the file record */
    FileRecord = (PFILE_RECORD_HEADER)calloc(1, BytesPerFileRecord);
    if (!FileRecord)
    {
        fprintf(stderr, "Failed to allocate file record\n");
        return 1;
    }

    DataAttrOffset = BuildFileRecord(FileRecord, BytesPerFileRecord);
    DataAttr = (PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + DataAttrOffset);

    /* Build the attribute context (what PrepareAttributeContext would create) */
    memset(&AttrContext, 0, sizeof(AttrContext));
    AttrContext.FileMFTIndex = 156;
    AttrContext.FileOwnerMFTIndex = 156;

    /* Allocate and copy the attribute record for the context */
    AttrContext.pRecord = (PNTFS_ATTR_RECORD)ExAllocatePoolWithTag(NonPagedPool, DataAttr->Length, TAG_NTFS);
    if (!AttrContext.pRecord)
    {
        fprintf(stderr, "Failed to allocate attr context record\n");
        free(FileRecord);
        return 1;
    }
    memcpy(AttrContext.pRecord, DataAttr, DataAttr->Length);

    printf("\nGrowing $DATA from %u to %u bytes (resident path)...\n",
           AttrContext.pRecord->Resident.ValueLength, DataSize);
    printf("AttrOffset=%u, old Length=%u, ValueOffset=%u\n",
           DataAttrOffset, AttrContext.pRecord->Length,
           AttrContext.pRecord->Resident.ValueOffset);

    /* Check if it will fit */
    {
        ULONG newAttrLen = ALIGN_UP_BY(DataSize + AttrContext.pRecord->Resident.ValueOffset, ATTR_RECORD_ALIGNMENT);
        ULONG newBytesInUse = DataAttrOffset + newAttrLen + sizeof(ULONG) * 2;
        printf("Expected new attr length: %u\n", newAttrLen);
        printf("Expected new BytesInUse:  %u / %u (%s)\n",
               newBytesInUse, BytesPerFileRecord,
               newBytesInUse <= BytesPerFileRecord ? "FITS" : "OVERFLOW!");
    }

    /* Set a 5-second alarm to detect infinite loops */
    signal(SIGALRM, alarm_handler);
    alarm(5);

    printf("\nCalling InternalSetResidentAttributeLength...\n");
    fflush(stdout);
    fflush(stderr);

    Status = InternalSetResidentAttributeLength(&Vcb, &AttrContext, FileRecord,
                                                DataAttrOffset, DataSize);

    alarm(0);  /* cancel alarm */

    printf("Returned: 0x%08x (%s)\n\n", Status,
           NT_SUCCESS(Status) ? "SUCCESS" : "FAILED");

    if (NT_SUCCESS(Status))
    {
        printf("Post-operation state:\n");
        printf("  FileRecord->BytesInUse: %u / %u\n",
               FileRecord->BytesInUse, BytesPerFileRecord);
        printf("  AttrContext->pRecord->Length: %u\n", AttrContext.pRecord->Length);
        printf("  AttrContext->pRecord->Resident.ValueLength: %u\n",
               AttrContext.pRecord->Resident.ValueLength);
        printf("  AttrContext->pRecord->IsNonResident: %u\n",
               AttrContext.pRecord->IsNonResident);

        DumpFileRecord((PUCHAR)FileRecord, BytesPerFileRecord);

        /* Verify the result */
        int errors = 0;
        if (AttrContext.pRecord->Resident.ValueLength != DataSize)
        {
            printf("  ERROR: ValueLength mismatch: got %u, expected %u\n",
                   AttrContext.pRecord->Resident.ValueLength, DataSize);
            errors++;
        }
        if (FileRecord->BytesInUse > BytesPerFileRecord)
        {
            printf("  ERROR: BytesInUse (%u) exceeds BytesAllocated (%u)!\n",
                   FileRecord->BytesInUse, BytesPerFileRecord);
            errors++;
        }

        /* Verify we can walk attributes cleanly */
        PNTFS_ATTR_RECORD walk = (PNTFS_ATTR_RECORD)((PUCHAR)FileRecord + FileRecord->AttributeOffset);
        int attrCount = 0;
        while ((PUCHAR)walk < (PUCHAR)FileRecord + FileRecord->BytesInUse)
        {
            if (walk->Type == AttributeEnd) break;
            if (walk->Length == 0)
            {
                printf("  ERROR: Zero-length attribute at offset 0x%lx!\n",
                       (unsigned long)((PUCHAR)walk - (PUCHAR)FileRecord));
                errors++;
                break;
            }
            attrCount++;
            walk = (PNTFS_ATTR_RECORD)((PUCHAR)walk + walk->Length);
        }
        printf("  Walked %d attributes successfully, end marker %s\n",
               attrCount, walk->Type == AttributeEnd ? "found" : "MISSING");

        if (errors == 0)
            printf("\n*** TEST PASSED ***\n");
        else
            printf("\n*** TEST FAILED: %d error(s) ***\n", errors);
    }
    else
    {
        printf("*** TEST FAILED: function returned error ***\n");
    }

    /* Cleanup */
    if (AttrContext.pRecord)
        ExFreePoolWithTag(AttrContext.pRecord, TAG_NTFS);
    free(FileRecord);

    return NT_SUCCESS(Status) ? 0 : 1;
}
