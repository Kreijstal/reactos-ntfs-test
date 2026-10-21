/*
 * Test: read from a real QEMU-installed NTFS disk image (with MBR)
 * and look up files that the kernel NTFS driver fails to find.
 *
 * Usage: ./test_qemu_lookup /tmp/rostest3.img
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "ntfs.h"

static int g_disk_fd = -1;
static LONGLONG g_partition_offset = 0; /* bytes */
static NTFS_GLOBAL_DATA _NtfsGlobalDataStorage;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_NtfsGlobalDataStorage;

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

static LONGLONG find_ntfs_partition(int fd)
{
    unsigned char mbr[512];
    if (pread(fd, mbr, 512, 0) != 512) return -1;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        /* No MBR — check if it's a raw NTFS volume */
        if (memcmp(mbr+3, "NTFS    ", 8) == 0) return 0;
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        unsigned char *e = mbr + 0x1BE + i*16;
        unsigned char ptype = e[4];
        if (ptype == 0x07 || ptype == 0x17 || ptype == 0x27) {
            unsigned int lba = e[8] | (e[9]<<8) | (e[10]<<16) | (e[11]<<24);
            return (LONGLONG)lba * 512;
        }
    }
    return -1;
}

int main(int argc, char *argv[])
{
    const char *img = argc > 1 ? argv[1] : "/tmp/rostest3.img";
    NTFS_VCB Vcb;
    NTSTATUS Status;
    int failures = 0, total = 0;

    g_disk_fd = open(img, O_RDONLY);
    if (g_disk_fd < 0) { perror(img); return 1; }

    g_partition_offset = find_ntfs_partition(g_disk_fd);
    if (g_partition_offset < 0) {
        fprintf(stderr, "No NTFS partition found\n");
        return 1;
    }
    printf("NTFS partition at byte offset %lld (LBA %lld)\n",
           (long long)g_partition_offset, (long long)(g_partition_offset/512));

    memset(&Vcb,0,sizeof(Vcb));
    NtfsGlobalData->EnableWriteSupport = FALSE;
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);
    {
        BOOT_SECTOR bs;
        NtfsReadDisk(NULL,0,sizeof(bs),512,(PUCHAR)&bs,FALSE);
        if (memcmp(bs.OEMID, "NTFS    ", 8) != 0) {
            fprintf(stderr, "Not NTFS at partition offset\n");
            return 1;
        }
        Vcb.NtfsInfo.BytesPerSector = bs.BPB.BytesPerSector;
        Vcb.NtfsInfo.SectorsPerCluster = bs.BPB.SectorsPerCluster;
        Vcb.NtfsInfo.BytesPerCluster = Vcb.NtfsInfo.BytesPerSector * Vcb.NtfsInfo.SectorsPerCluster;
        Vcb.NtfsInfo.SectorCount = bs.EBPB.SectorCount;
        Vcb.NtfsInfo.ClusterCount = Vcb.NtfsInfo.SectorCount / Vcb.NtfsInfo.SectorsPerCluster;
        Vcb.NtfsInfo.MftStart.QuadPart = bs.EBPB.MftLocation * Vcb.NtfsInfo.BytesPerCluster;
        Vcb.NtfsInfo.MftMirrStart.QuadPart = bs.EBPB.MftMirrLocation * Vcb.NtfsInfo.BytesPerCluster;
        if (bs.EBPB.ClustersPerMftRecord > 0)
            Vcb.NtfsInfo.BytesPerFileRecord = bs.EBPB.ClustersPerMftRecord * Vcb.NtfsInfo.BytesPerCluster;
        else
            Vcb.NtfsInfo.BytesPerFileRecord = 1 << (-bs.EBPB.ClustersPerMftRecord);
        if (bs.EBPB.ClustersPerIndexRecord > 0)
            Vcb.NtfsInfo.BytesPerIndexRecord = bs.EBPB.ClustersPerIndexRecord * Vcb.NtfsInfo.BytesPerCluster;
        else
            Vcb.NtfsInfo.BytesPerIndexRecord = 1 << (-bs.EBPB.ClustersPerIndexRecord);
    }
    ExInitializeNPagedLookasideList(&Vcb.FileRecLookasideList,NULL,NULL,0,
                                     Vcb.NtfsInfo.BytesPerFileRecord,0,0);
    NtfsTestInitVcbResources(&Vcb);
    {
        PFILE_RECORD_HEADER Mft0 = malloc(Vcb.NtfsInfo.BytesPerFileRecord);
        NtfsReadDisk(NULL, Vcb.NtfsInfo.MftStart.QuadPart,
                     Vcb.NtfsInfo.BytesPerFileRecord, 512, (PUCHAR)Mft0, FALSE);
        FixupUpdateSequenceArray(&Vcb, &Mft0->Ntfs);
        Vcb.MasterFileTable = Mft0;
        FindAttribute(&Vcb, Mft0, AttributeData, L"", 0, &Vcb.MFTContext, &Vcb.MftDataOffset);
    }
    printf("NTFS: bps=%u spc=%u bpc=%u recsize=%u idxsize=%u clusters=%u\n",
           Vcb.NtfsInfo.BytesPerSector, Vcb.NtfsInfo.SectorsPerCluster,
           Vcb.NtfsInfo.BytesPerCluster, Vcb.NtfsInfo.BytesPerFileRecord,
           Vcb.NtfsInfo.BytesPerIndexRecord,
           (unsigned)Vcb.NtfsInfo.ClusterCount);

    /* Test the same lookups that fail in the kernel */
    static const struct { ULONGLONG dir_mft; const char *name; } tests[] = {
        { 5, "ReactOS" },
        { 5, "SystemRoot" },
        { 5, "Documents and Settings" },
        { 5, "Program Files" },
        { 5, "pagefile.sys" },
        { 5, "freeldr.ini" },
        { 5, "$Extend" },
        { 0, NULL }
    };

    printf("\n=== Root directory lookups ===\n");
    for (int i = 0; tests[i].name != NULL; i++) {
        WCHAR wname[256];
        int wlen = strlen(tests[i].name);
        for (int j = 0; j < wlen; j++) wname[j] = (WCHAR)(unsigned char)tests[i].name[j];
        wname[wlen] = 0;

        UNICODE_STRING searchName;
        searchName.Buffer = wname;
        searchName.Length = wlen * sizeof(WCHAR);
        searchName.MaximumLength = searchName.Length;

        ULONG firstEntry = 0;
        ULONGLONG foundMft = 0;
        Status = NtfsFindMftRecord(&Vcb, tests[i].dir_mft, &searchName,
                                    &firstEntry, FALSE, FALSE, &foundMft);
        total++;
        if (NT_SUCCESS(Status))
            printf("  PASS: '%s' -> MFT %llu\n", tests[i].name, (unsigned long long)foundMft);
        else {
            printf("  FAIL: '%s' -> 0x%x\n", tests[i].name, (unsigned)Status);
            failures++;
        }
    }

    /* If ReactOS dir found, test subdirectory lookups */
    {
        ULONG fe = 0;
        ULONGLONG reactos_mft = 0;
        WCHAR rw[] = {'R','e','a','c','t','O','S',0};
        UNICODE_STRING rn = { 14, 14, rw };
        NtfsFindMftRecord(&Vcb, 5, &rn, &fe, FALSE, FALSE, &reactos_mft);
        if (reactos_mft != 0) {
            printf("\n=== ReactOS subdirectory lookups (MFT %llu) ===\n",
                   (unsigned long long)reactos_mft);
            static const char *subfiles[] = {
                "system32", "system", "bootstat.dat", NULL
            };
            for (int i = 0; subfiles[i] != NULL; i++) {
                WCHAR wname[256];
                int wlen = strlen(subfiles[i]);
                for (int j = 0; j < wlen; j++) wname[j] = (WCHAR)(unsigned char)subfiles[i][j];
                wname[wlen] = 0;
                UNICODE_STRING sn = { wlen*2, wlen*2, wname };
                fe = 0;
                ULONGLONG found = 0;
                Status = NtfsFindMftRecord(&Vcb, reactos_mft, &sn, &fe, FALSE, FALSE, &found);
                total++;
                if (NT_SUCCESS(Status))
                    printf("  PASS: '%s' -> MFT %llu\n", subfiles[i], (unsigned long long)found);
                else {
                    printf("  FAIL: '%s' -> 0x%x\n", subfiles[i], (unsigned)Status);
                    failures++;
                }
            }
        }
    }

    printf("\n=== Results: %d/%d passed (%d failed) ===\n",
           total - failures, total, failures);
    printf("%s\n", failures ? "FAIL" : "ALL PASS");

    close(g_disk_fd);
    return failures ? 1 : 0;
}
