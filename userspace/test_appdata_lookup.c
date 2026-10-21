/*
 * Test: look up 'Application Data' in the Default User directory
 * on a real ReactOS NTFS image. Reproduces the DOS 8.3 name
 * collation bug where APPLIC~1 confuses BrowseIndexEntries.
 *
 * Usage: ./test_appdata_lookup /tmp/reactos-ntfs.img
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "ntfs.h"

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
NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT DO, LONGLONG O, ULONG L, ULONG S, const PUCHAR B)
{ return STATUS_MEDIA_WRITE_PROTECTED; }
NTSTATUS NtfsReadDiskCached(PDEVICE_EXTENSION V, LONGLONG O, ULONG L, PUCHAR B)
{ return NtfsReadDisk(NULL, O, L, 512, B, FALSE); }
NTSTATUS NtfsWriteDiskCached(PDEVICE_EXTENSION V, LONGLONG O, ULONG L, const PUCHAR B)
{ return STATUS_MEDIA_WRITE_PROTECTED; }
NTSTATUS NtfsReadSectors(PDEVICE_OBJECT DO, ULONG S, ULONG C, ULONG SS, PUCHAR B, BOOLEAN O)
{ return NtfsReadDisk(DO, (LONGLONG)S*SS, C*SS, SS, B, O); }
ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION D, PFILE_RECORD_HEADER F, PCWSTR S, ULONG SL, PULONGLONG A)
{ if(A)*A=0; return 0; }

int main(int argc, char *argv[])
{
    const char *img = argc > 1 ? argv[1] : "/tmp/reactos-ntfs.img";
    NTFS_VCB Vcb;
    NTSTATUS Status;
    ULONGLONG MftIndex;
    ULONG FirstEntry;
    UNICODE_STRING name;
    int failures = 0;

    g_disk_fd = open(img, O_RDONLY);
    if (g_disk_fd < 0) { perror(img); return 1; }

    memset(&Vcb,0,sizeof(Vcb));
    NtfsGlobalData->EnableWriteSupport = FALSE;
    {
        BOOT_SECTOR bs2;
        NtfsReadDisk(NULL,0,sizeof(bs2),512,(PUCHAR)&bs2,FALSE);
        Vcb.NtfsInfo.BytesPerSector = bs2.BPB.BytesPerSector;
        Vcb.NtfsInfo.SectorsPerCluster = bs2.BPB.SectorsPerCluster;
        Vcb.NtfsInfo.BytesPerCluster = Vcb.NtfsInfo.BytesPerSector * Vcb.NtfsInfo.SectorsPerCluster;
        Vcb.NtfsInfo.MftStart.QuadPart = bs2.EBPB.MftLocation * Vcb.NtfsInfo.BytesPerCluster;
        Vcb.NtfsInfo.MftMirrStart.QuadPart = bs2.EBPB.MftMirrLocation * Vcb.NtfsInfo.BytesPerCluster;
        if (bs2.EBPB.ClustersPerMftRecord > 0)
            Vcb.NtfsInfo.BytesPerFileRecord = bs2.EBPB.ClustersPerMftRecord * Vcb.NtfsInfo.BytesPerCluster;
        else
            Vcb.NtfsInfo.BytesPerFileRecord = 1 << (-bs2.EBPB.ClustersPerMftRecord);
        if (bs2.EBPB.ClustersPerIndexRecord > 0)
            Vcb.NtfsInfo.BytesPerIndexRecord = bs2.EBPB.ClustersPerIndexRecord * Vcb.NtfsInfo.BytesPerCluster;
        else
            Vcb.NtfsInfo.BytesPerIndexRecord = 1 << (-bs2.EBPB.ClustersPerIndexRecord);
    }
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList,NULL,NULL,0,
                                     Vcb.NtfsInfo.BytesPerFileRecord,'rFxN',0);
    NtfsTestInitVcbResources(&Vcb);
    /* Read MFT record 0 and set up MFT context */
    {
        PFILE_RECORD_HEADER Mft0 = malloc(Vcb.NtfsInfo.BytesPerFileRecord);
        NtfsReadDisk(NULL, Vcb.NtfsInfo.MftStart.QuadPart,
                     Vcb.NtfsInfo.BytesPerFileRecord, 512, (PUCHAR)Mft0, FALSE);
        FixupUpdateSequenceArray(&Vcb, &Mft0->Ntfs);
        Vcb.MasterFileTable = Mft0;
        FindAttribute(&Vcb, Mft0, AttributeData, L"", 0, &Vcb.MFTContext, &Vcb.MftDataOffset);
    }
    printf("NTFS: bps=%u spc=%u recsize=%u\n",
           Vcb.NtfsInfo.BytesPerSector, Vcb.NtfsInfo.SectorsPerCluster,
           Vcb.NtfsInfo.BytesPerFileRecord);

    /* Find Documents and Settings -> Default User */
    FirstEntry=0; RtlInitUnicodeString(&name, L"Documents and Settings");
    Status = NtfsFindMftRecord(&Vcb, 5, &name, &FirstEntry, FALSE, FALSE, &MftIndex);
    if (!NT_SUCCESS(Status)) { printf("SKIP: no 'Documents and Settings'\n"); return 0; }
    ULONGLONG docs = MftIndex;

    FirstEntry=0; RtlInitUnicodeString(&name, L"Default User");
    Status = NtfsFindMftRecord(&Vcb, docs, &name, &FirstEntry, FALSE, FALSE, &MftIndex);
    if (!NT_SUCCESS(Status)) { printf("SKIP: no 'Default User'\n"); return 0; }
    ULONGLONG defuser = MftIndex;
    printf("Default User: MFT %llu\n", (unsigned long long)defuser);

    /* Enumerate to see all entries including DOS names */
    printf("\n=== Entries in Default User ===\n");
    for (ULONG e=0; e<50; e++) {
        PFILE_RECORD_HEADER rec; ULONGLONG m; UNICODE_STRING s;
        RtlInitUnicodeString(&s, L"*");
        if (!NT_SUCCESS(NtfsFindFileAt(&Vcb,&s,&e,&rec,&m,defuser,FALSE))) break;
        PFILENAME_ATTRIBUTE fn = GetBestFileNameFromRecord(&Vcb, rec);
        if (fn) printf("  [%u] MFT=%llu '%.*S' type=%u\n", e, (unsigned long long)m,
                       fn->NameLength, fn->Name, fn->NameType);
        ExFreeToNPagedLookasideList(&Vcb.FileRecLookasideList, rec);
    }

    /* THE TEST */
    printf("\n=== Exact lookup: 'Application Data' ===\n");
    FirstEntry=0; RtlInitUnicodeString(&name, L"Application Data");
    Status = NtfsFindMftRecord(&Vcb, defuser, &name, &FirstEntry, FALSE, FALSE, &MftIndex);
    if (NT_SUCCESS(Status))
        printf("PASS: found at MFT %llu\n", (unsigned long long)MftIndex);
    else { printf("FAIL: not found (0x%lx)\n", (long)Status); failures++; }

    close(g_disk_fd);
    printf("\n%s\n", failures ? "FAIL" : "ALL PASS");
    return failures;
}
