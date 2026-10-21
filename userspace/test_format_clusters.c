/*
 * test_format_clusters - ntfslib's NtfsFormat against Windows' on-disk rules,
 * for every NTFS cluster size Windows' format offers (512 bytes .. 2 MiB).
 *
 * Phase 1  cluster sizes.  For 512..2M on 512-byte sectors: format a 256 MiB
 *          volume, check the BPB encoding
 *          (SectorsPerCluster > 128 is stored as 256 - log2, the Windows 10
 *          1709+ form ntfs-3g also decodes) and the root INDEX_ROOT's
 *          ClustersPerIndexBlock (512-byte units when an index block is
 *          smaller than a cluster), check it with ntfslib's checker,
 *          mount it through the driver, create a directory with enough
 *          entries to split its index, write/read a multi-cluster file,
 *          delete files, dismount, check again, remount and verify.
 * Phase 2  $LogFile size and $MFT/$MFTMirr placement for a range of volume
 *          sizes, read raw from the image:
 *            $LogFile   Windows' sizing as ntfs-3g's mkntfs documents it:
 *                       <= 200 MiB -> 2 MiB, >= 12 GiB -> 64 MiB, between
 *                       volume/200 rounded down to a cluster; never < 2 MiB
 *            $MFTMirr   first cluster after the 8 KiB $Boot (LCN 2 with 4K
 *                       clusters), named by the BPB and by $MFTMirr's run
 *            $MFT       LCN min(clusters / 3, 3 GiB / cluster size): 0xC0000
 *                       with 4K clusters on big volumes, 8533 on Windows 7's
 *                       25599-cluster System Reserved partition, 43690 on a
 *                       512 MiB volume
 * Phase 3  the fmifs callback reports PROGRESS 100 before DONE(TRUE).
 *
 * If ntfs-3g's ntfsfix/ntfsinfo/ntfscluster are installed, every Phase 1
 * image is also checked with "ntfsfix -n", "ntfsinfo -m" and
 * "ntfscluster -I 1" (read only; nothing mounted).
 *
 * Usage: ./test_format_clusters [image-path-prefix]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "ntfs_fixture.h"
#include "fakedisk.h"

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

static NTFS_FIXTURE Fix;
static char g_Prefix[400];
static int g_HaveNtfs3g;

/* ------------------------------------------------------------------------
 * Raw image reading
 * ------------------------------------------------------------------------ */

typedef struct
{
    unsigned Bps;
    unsigned SpcByte;
    ULONGLONG Spc;
    ULONGLONG ClusterSize;
    ULONGLONG TotalSectors;
    ULONGLONG ClusterCount;
    ULONGLONG MftLcn;
    ULONGLONG MirrLcn;
    signed char CpMftRecord;
    signed char CpIndexRecord;
} RAW_BPB;

static int
RawRead(int Fd, ULONGLONG Offset, void *Buf, size_t Len)
{
    return pread(Fd, Buf, Len, (off_t)Offset) == (ssize_t)Len ? 0 : -1;
}

static ULONGLONG
Le(const UCHAR *P, int Bytes)
{
    ULONGLONG V = 0;
    while (Bytes--)
        V = (V << 8) | P[Bytes];
    return V;
}

static int
ReadBpb(int Fd, RAW_BPB *B)
{
    UCHAR S[512];

    if (RawRead(Fd, 0, S, sizeof(S)) != 0 || memcmp(S + 3, "NTFS    ", 8) != 0)
        return -1;
    B->Bps = (unsigned)Le(S + 0x0B, 2);
    B->SpcByte = S[0x0D];
    B->Spc = B->SpcByte <= 0x80 ? B->SpcByte : (1ULL << (256 - B->SpcByte));
    B->ClusterSize = B->Spc * B->Bps;
    B->TotalSectors = Le(S + 0x28, 8);
    B->ClusterCount = B->TotalSectors / B->Spc;
    B->MftLcn = Le(S + 0x30, 8);
    B->MirrLcn = Le(S + 0x38, 8);
    B->CpMftRecord = (signed char)S[0x40];
    B->CpIndexRecord = (signed char)S[0x44];
    return 0;
}

/* Reads MFT record Index (fixed up) from the $MFT start the BPB names. */
static int
ReadRecord(int Fd, const RAW_BPB *B, ULONGLONG MftLcn, unsigned Index, UCHAR *Rec)
{
    unsigned UsaOff, UsaCount, i;

    if (RawRead(Fd, MftLcn * B->ClusterSize + (ULONGLONG)Index * 1024, Rec, 1024) != 0 ||
        memcmp(Rec, "FILE", 4) != 0)
        return -1;
    UsaOff = (unsigned)Le(Rec + 4, 2);
    UsaCount = (unsigned)Le(Rec + 6, 2);
    for (i = 1; i < UsaCount && i * 512 <= 1024; i++)
    {
        Rec[i * 512 - 2] = Rec[UsaOff + 2 * i];
        Rec[i * 512 - 1] = Rec[UsaOff + 2 * i + 1];
    }
    return 0;
}

/* Unnamed non-resident $DATA of a record: data size and first run's LCN. */
static int
DataInfo(const UCHAR *Rec, ULONGLONG *DataSize, ULONGLONG *FirstLcn)
{
    unsigned Off = (unsigned)Le(Rec + 0x14, 2);

    while (Off + 16 <= 1024)
    {
        ULONG Type = (ULONG)Le(Rec + Off, 4), Len = (ULONG)Le(Rec + Off + 4, 4);
        if (Type == 0xFFFFFFFF || Len == 0)
            break;
        if (Type == 0x80 && Rec[Off + 9] == 0 && Rec[Off + 8] == 1)
        {
            const UCHAR *Run = Rec + Off + Le(Rec + Off + 0x20, 2);
            unsigned LenBytes = Run[0] & 0xF, OffBytes = Run[0] >> 4;
            LONGLONG Lcn = 0;
            unsigned k;
            for (k = 0; k < OffBytes; k++)
                Lcn |= (LONGLONG)Run[1 + LenBytes + k] << (8 * k);
            if (OffBytes && (Run[LenBytes + OffBytes] & 0x80))
                Lcn -= (LONGLONG)1 << (8 * OffBytes);
            *DataSize = Le(Rec + Off + 0x30, 8);
            *FirstLcn = (ULONGLONG)Lcn;
            return 0;
        }
        Off += Len;
    }
    return -1;
}

/* ------------------------------------------------------------------------
 * Windows' rules
 * ------------------------------------------------------------------------ */

static unsigned
Log2(ULONGLONG V)
{
    unsigned L = 0;
    while (V > 1) { V >>= 1; L++; }
    return L;
}

static unsigned
ExpectedSpcByte(ULONGLONG Spc)
{
    return Spc <= 128 ? (unsigned)Spc : 256 - Log2(Spc);
}

static ULONGLONG
ExpectedLogFileSize(ULONGLONG VolumeBytes, ULONGLONG ClusterSize)
{
    ULONGLONG Size;

    if (VolumeBytes <= 200ULL << 20)
        Size = 2ULL << 20;
    else if (VolumeBytes >= 12ULL << 30)
        Size = 64ULL << 20;
    else
        Size = (VolumeBytes / 200) & ~(ClusterSize - 1);
    if (Size < 2ULL << 20)
        Size = 2ULL << 20;
    return (Size + ClusterSize - 1) & ~(ClusterSize - 1);
}

static ULONGLONG
ExpectedMirrLcn(ULONGLONG ClusterSize)
{
    return (8192 + ClusterSize - 1) / ClusterSize;
}

static ULONGLONG
ExpectedMftLcn(ULONGLONG ClusterCount, ULONGLONG ClusterSize)
{
    ULONGLONG Third = ClusterCount / 3, Cap = (3ULL << 30) / ClusterSize;
    return Third < Cap ? Third : Cap;
}

/* ------------------------------------------------------------------------
 * Helpers on the mounted volume
 * ------------------------------------------------------------------------ */

static void
W(const char *A, WCHAR *Out)
{
    while ((*Out++ = (WCHAR)(UCHAR)*A++) != 0)
        ;
}

static NTSTATUS
Create(const char *Path, ULONG Disposition, ULONG Options, PFILE_OBJECT *F)
{
    WCHAR Buf[600];
    W(Path, Buf);
    *F = NULL;
    return NtfsFixtureCreate(&Fix, NULL, Buf, FILE_ALL_ACCESS, FILE_ATTRIBUTE_NORMAL,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, Disposition,
                             Options | FILE_SYNCHRONOUS_IO_NONALERT, F, NULL);
}

static NTSTATUS
Delete(const char *Path)
{
    FILE_DISPOSITION_INFORMATION Disp = { TRUE };
    PFILE_OBJECT F;
    NTSTATUS Status = Create(Path, FILE_OPEN, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureSetInformation(&Fix, F, FileDispositionInformation, &Disp, sizeof(Disp),
                                       NULL, FALSE);
    NtfsFixtureClose(&Fix, F);
    return Status;
}

static void
Fill(UCHAR *Buf, ULONG Len, ULONG Seed)
{
    ULONG i;
    for (i = 0; i < Len; i++)
        Buf[i] = (UCHAR)((i * 131 + Seed * 7 + (i >> 9)) & 0xFF);
}

#define NFILES 300

static int
FileExists(const char *Path)
{
    PFILE_OBJECT F;
    if (!NT_SUCCESS(Create(Path, FILE_OPEN, 0, &F)))
        return 0;
    NtfsFixtureClose(&Fix, F);
    return 1;
}

/* ------------------------------------------------------------------------
 * Phase 1
 * ------------------------------------------------------------------------ */

static void
Ntfs3gOracle(const char *Img, ULONGLONG ClusterSize)
{
    char Cmd[1200];
    int Rc;

    if (!g_HaveNtfs3g)
        return;
    snprintf(Cmd, sizeof(Cmd), "ntfsfix -n '%s' > '%s.ntfsfix.log' 2>&1", Img, Img);
    Rc = system(Cmd);
    CHECK(Rc == 0, "ntfs-3g: ntfsfix -n accepts the %llu-byte-cluster volume (rc %d, see %s.ntfsfix.log)",
          (unsigned long long)ClusterSize, Rc, Img);
    snprintf(Cmd, sizeof(Cmd),
             "ntfsinfo -m '%s' 2>&1 | grep -q 'Cluster Size: %llu$'", Img,
             (unsigned long long)ClusterSize);
    Rc = system(Cmd);
    CHECK(Rc == 0, "ntfs-3g: ntfsinfo -m reports Cluster Size %llu", (unsigned long long)ClusterSize);
    snprintf(Cmd, sizeof(Cmd),
             "ntfscluster -I 1 '%s' 2>&1 | grep -q 'Dump: /\\$MFTMirr'", Img);
    Rc = system(Cmd);
    CHECK(Rc == 0, "ntfs-3g: ntfscluster -I 1 walks $MFTMirr");
    snprintf(Cmd, sizeof(Cmd), "%s.ntfsfix.log", Img);
    unlink(Cmd);
}

static void
ClusterCycle(ULONG SectorSize, ULONG ClusterSize)
{
    char Img[512], Path[64];
    RAW_BPB B;
    FILE_FS_SIZE_INFORMATION Size;
    PFILE_OBJECT F, Vol;
    UCHAR *Data, *Back;
    ULONG DataLen = 2 * ClusterSize + 4097;
    ULONG_PTR Done;
    NTSTATUS Status;
    int Fd, i, Bad;

    printf("\n=== %u-byte sectors, %u-byte clusters ===\n", SectorSize, ClusterSize);
    snprintf(Img, sizeof(Img), "%s.c%u.s%u.img", g_Prefix, ClusterSize, SectorSize);

    if (NtfsFixtureFormat(Img, 256ULL << 20, SectorSize, ClusterSize, NULL) != 0)
    {
        CHECK(0, "NtfsFormat with %u-byte clusters", ClusterSize);
        unlink(Img);
        return;
    }
    CHECK(1, "NtfsFormat with %u-byte clusters", ClusterSize);

    Fd = open(Img, O_RDONLY);
    if (Fd < 0 || ReadBpb(Fd, &B) != 0)
    {
        CHECK(0, "boot sector readable");
        if (Fd >= 0) close(Fd);
        unlink(Img);
        return;
    }
    close(Fd);
    CHECK(B.Bps == SectorSize && B.ClusterSize == ClusterSize,
          "BPB decodes to %u x %llu = %llu-byte clusters", B.Bps, (unsigned long long)B.Spc,
          (unsigned long long)B.ClusterSize);
    CHECK(B.SpcByte == ExpectedSpcByte(ClusterSize / SectorSize),
          "BPB SectorsPerCluster byte 0x%02x (Windows: 0x%02x)", B.SpcByte,
          ExpectedSpcByte(ClusterSize / SectorSize));
    CHECK(B.CpMftRecord == (ClusterSize <= 1024 ? (signed char)(1024 / ClusterSize) : -10),
          "ClustersPerMftRecord %d", B.CpMftRecord);
    CHECK(B.CpIndexRecord == (ClusterSize <= 4096 ? (signed char)(4096 / ClusterSize) : -12),
          "ClustersPerIndexRecord %d", B.CpIndexRecord);

    {
        UCHAR Root[1024];
        unsigned Off, Want = ClusterSize <= 4096 ? 4096 / ClusterSize : 4096 / 512;
        int Got = -1;

        Fd = open(Img, O_RDONLY);
        if (Fd >= 0 && ReadRecord(Fd, &B, B.MftLcn, 5, Root) == 0)
        {
            for (Off = (unsigned)Le(Root + 0x14, 2); Off + 16 <= 1024 && Le(Root + Off, 4) != 0xFFFFFFFF;
                 Off += (unsigned)Le(Root + Off + 4, 4))
            {
                if (Le(Root + Off, 4) == 0x90)
                {
                    Got = Root[Off + Le(Root + Off + 0x14, 2) + 0x0C];
                    break;
                }
            }
        }
        if (Fd >= 0) close(Fd);
        CHECK(Got == (int)Want, "root INDEX_ROOT ClustersPerIndexBlock %d (Windows: %u)", Got, Want);
    }

    Ntfs3gOracle(Img, ClusterSize);

    if (!NT_SUCCESS(NtfsFixtureAttach(&Fix, Img, 0, 0, SectorSize, FALSE, FALSE)))
    {
        CHECK(0, "attach");
        unlink(Img);
        return;
    }
    CHECK(NtfsFixtureCheck(&Fix, "fresh") == 0, "fresh volume checks clean");

    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status), "driver mounts the %u-byte-cluster volume (0x%x)", ClusterSize,
          (unsigned)Status);
    if (!NT_SUCCESS(Status))
    {
        NtfsFixtureDetach(&Fix);
        unlink(Img);
        return;
    }

    if (NT_SUCCESS(Create("", FILE_OPEN, 0, &Vol)))
    {
        Status = NtfsFixtureQueryVolume(&Fix, Vol, FileFsSizeInformation, &Size, sizeof(Size), NULL);
        CHECK(NT_SUCCESS(Status) &&
              (ULONGLONG)Size.SectorsPerAllocationUnit * Size.BytesPerSector == ClusterSize,
              "FileFsSizeInformation: %lu x %lu bytes per allocation unit",
              (unsigned long)Size.SectorsPerAllocationUnit, (unsigned long)Size.BytesPerSector);
        NtfsFixtureClose(&Fix, Vol);
    }

    Status = Create("\\dir", FILE_CREATE, FILE_DIRECTORY_FILE, &F);
    CHECK(NT_SUCCESS(Status), "create \\dir (0x%x)", (unsigned)Status);
    if (F) NtfsFixtureClose(&Fix, F);

    Bad = 0;
    for (i = 0; i < NFILES; i++)
    {
        char Name[128];
        snprintf(Name, sizeof(Name), "\\dir\\a_reasonably_long_file_name_to_fill_index_blocks_%04d.txt", i);
        Status = Create(Name, FILE_CREATE, FILE_NON_DIRECTORY_FILE, &F);
        if (!NT_SUCCESS(Status)) { if (!Bad) printf("    create %s: 0x%x\n", Name, (unsigned)Status); Bad++; continue; }
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(Bad == 0, "create %d files in \\dir (index split) (%d failed)", NFILES, Bad);

    Data = malloc(DataLen);
    Back = malloc(DataLen);
    Fill(Data, DataLen, ClusterSize);
    Status = Create("\\dir\\big.bin", FILE_CREATE, FILE_NON_DIRECTORY_FILE, &F);
    CHECK(NT_SUCCESS(Status), "create \\dir\\big.bin (0x%x)", (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        Done = 0;
        Status = NtfsFixtureWrite(&Fix, F, 0, Data, DataLen, FALSE, &Done);
        CHECK(NT_SUCCESS(Status) && Done == DataLen, "write %u bytes (0x%x, %lu)", DataLen,
              (unsigned)Status, (unsigned long)Done);
        NtfsFixtureClose(&Fix, F);
    }
    Status = Create("\\dir\\big.bin", FILE_OPEN, FILE_NON_DIRECTORY_FILE, &F);
    if (NT_SUCCESS(Status))
    {
        memset(Back, 0, DataLen);
        Done = 0;
        Status = NtfsFixtureRead(&Fix, F, 0, Back, DataLen, FALSE, &Done);
        CHECK(NT_SUCCESS(Status) && Done == DataLen && memcmp(Data, Back, DataLen) == 0,
              "read back %u bytes intact (0x%x, %lu)", DataLen, (unsigned)Status, (unsigned long)Done);
        NtfsFixtureClose(&Fix, F);
    }

    Bad = 0;
    for (i = 0; i < NFILES; i += 2)
    {
        char Name[128];
        snprintf(Name, sizeof(Name), "\\dir\\a_reasonably_long_file_name_to_fill_index_blocks_%04d.txt", i);
        if (!NT_SUCCESS(Delete(Name))) Bad++;
    }
    CHECK(Bad == 0, "delete every second file (%d failed)", Bad);
    CHECK(NT_SUCCESS(Delete("\\dir\\big.bin")), "delete \\dir\\big.bin");

    CHECK(NT_SUCCESS(NtfsFixtureDismount(&Fix)), "dismount");
    CHECK(NtfsFixtureCheck(&Fix, "after cycle") == 0, "volume checks clean after the cycle");

    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status), "remount (0x%x)", (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        Bad = 0;
        for (i = 0; i < NFILES; i++)
        {
            snprintf(Path, sizeof(Path), "\\dir\\a_reasonably_long_file_name_to_fill_index_blocks_%04d.txt", i);
            if (FileExists(Path) != (i & 1)) Bad++;
        }
        CHECK(Bad == 0, "after remount exactly the odd files remain (%d wrong)", Bad);
        CHECK(!FileExists("\\dir\\big.bin"), "big.bin stays deleted");
        NtfsFixtureDismount(&Fix);
    }
    NtfsFixtureDetach(&Fix);

    Ntfs3gOracle(Img, ClusterSize);

    free(Data);
    free(Back);
    unlink(Img);
}

/* ------------------------------------------------------------------------
 * Phase 2
 * ------------------------------------------------------------------------ */

static void
LayoutCheck(ULONGLONG VolumeBytes, ULONG ClusterSize)
{
    char Img[512];
    UCHAR R0[1024], R1[1024], R2[1024], Mft[4096], Mirr[4096];
    RAW_BPB B;
    ULONGLONG Size, Lcn, MirrRunLcn, MftRunLcn, Want;
    int Fd;

    printf("\n=== layout: %llu MiB volume, %u-byte clusters ===\n",
           (unsigned long long)(VolumeBytes >> 20), ClusterSize);
    snprintf(Img, sizeof(Img), "%s.layout.img", g_Prefix);
    if (NtfsFixtureFormat(Img, VolumeBytes, 512, ClusterSize, NULL) != 0)
    {
        CHECK(0, "format");
        unlink(Img);
        return;
    }
    Fd = open(Img, O_RDONLY);
    if (Fd < 0 || ReadBpb(Fd, &B) != 0 ||
        ReadRecord(Fd, &B, B.MftLcn, 0, R0) != 0 ||
        ReadRecord(Fd, &B, B.MftLcn, 1, R1) != 0 ||
        ReadRecord(Fd, &B, B.MftLcn, 2, R2) != 0)
    {
        CHECK(0, "read boot sector and records 0-2");
        if (Fd >= 0) close(Fd);
        unlink(Img);
        return;
    }

    Want = ExpectedLogFileSize(B.ClusterCount * B.ClusterSize, B.ClusterSize);
    CHECK(DataInfo(R2, &Size, &Lcn) == 0 && Size == Want,
          "$LogFile is %llu bytes (Windows: %llu)", (unsigned long long)Size, (unsigned long long)Want);
    CHECK(Size >= 2ULL << 20, "$LogFile is at least 2 MiB");

    Want = ExpectedMirrLcn(B.ClusterSize);
    CHECK(B.MirrLcn == Want, "BPB $MFTMirr LCN %llu (Windows: %llu, right after $Boot)",
          (unsigned long long)B.MirrLcn, (unsigned long long)Want);
    CHECK(DataInfo(R1, &Size, &MirrRunLcn) == 0 && MirrRunLcn == B.MirrLcn,
          "$MFTMirr's $DATA starts at the BPB's LCN (%llu)", (unsigned long long)MirrRunLcn);

    Want = ExpectedMftLcn(B.ClusterCount, B.ClusterSize);
    CHECK(B.MftLcn == Want, "BPB $MFT LCN %llu (Windows: %llu = min(clusters/3, 3 GiB))",
          (unsigned long long)B.MftLcn, (unsigned long long)Want);
    CHECK(DataInfo(R0, &Size, &MftRunLcn) == 0 && MftRunLcn == B.MftLcn,
          "$MFT's $DATA starts at the BPB's LCN (%llu)", (unsigned long long)MftRunLcn);
    CHECK((B.MftLcn - B.MirrLcn) * B.ClusterSize >= (VolumeBytes / 4 < (2ULL << 30) ? VolumeBytes / 4 : (2ULL << 30)),
          "$MFT and $MFTMirr are %llu MiB apart",
          (unsigned long long)(((B.MftLcn - B.MirrLcn) * B.ClusterSize) >> 20));

    CHECK(RawRead(Fd, B.MftLcn * B.ClusterSize, Mft, sizeof(Mft)) == 0 &&
          RawRead(Fd, B.MirrLcn * B.ClusterSize, Mirr, sizeof(Mirr)) == 0 &&
          memcmp(Mft, Mirr, sizeof(Mft)) == 0, "$MFTMirr holds the first four records");
    close(Fd);

    if (!NT_SUCCESS(NtfsFixtureAttach(&Fix, Img, 0, 0, 512, TRUE, FALSE)))
        CHECK(0, "attach");
    else
    {
        CHECK(NtfsFixtureCheck(&Fix, "layout") == 0, "volume checks clean");
        NtfsFixtureDetach(&Fix);
    }
    unlink(Img);
}

/* ------------------------------------------------------------------------
 * Phase 3
 * ------------------------------------------------------------------------ */

enum { CB_PROGRESS = 0, CB_DONE = 11 };

static int g_LastPercent = -1, g_MaxPercent = -1, g_DoneSeen, g_DoneOk, g_PercentAfterDone;
static int g_PercentBeforeDone = -1;

static BOOLEAN
FormatCallback(int Command, ULONG SubAction, PVOID Info)
{
    (void)SubAction;
    if (Command == CB_PROGRESS)
    {
        int Pct = (int)*(ULONG *)Info;
        if (g_DoneSeen) g_PercentAfterDone = 1;
        if (Pct < g_LastPercent) g_MaxPercent = 1000;   /* went backwards */
        g_LastPercent = Pct;
        if (Pct > g_MaxPercent && g_MaxPercent != 1000) g_MaxPercent = Pct;
    }
    else if (Command == CB_DONE)
    {
        g_DoneSeen = 1;
        g_PercentBeforeDone = g_LastPercent;
        g_DoneOk = *(BOOLEAN *)Info;
    }
    return TRUE;
}

static void
ProgressCheck(void)
{
    static const uint16_t Name[] = { '\\','D','e','v','i','c','e','\\','H','o','s','t',
                                     'I','m','a','g','e', 0 };
    char Img[512];
    FAKEDISK_FILE File;
    FAKEDISK Disk;
    FAKEDISK_STRING Root;
    unsigned char Ok;
    int Fd;

    printf("\n=== progress callback ===\n");
    snprintf(Img, sizeof(Img), "%s.progress.img", g_Prefix);
    Fd = open(Img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (Fd < 0 || ftruncate(Fd, 64LL << 20) != 0)
    {
        CHECK(0, "create image");
        return;
    }
    File.Fd = Fd;
    File.PartitionOffset = 0;
    memset(&Disk, 0, sizeof(Disk));
    Disk.Name = Name;
    Disk.Length = 64ULL << 20;
    Disk.SectorSize = 512;
    Disk.Context = &File;
    Disk.Write = FakeDiskFileWrite;
    Disk.Flush = FakeDiskFileFlush;
    if (FakeDiskInsert(&Disk) != 0)
    {
        CHECK(0, "insert fake disk");
        close(Fd);
        unlink(Img);
        return;
    }
    FakeDiskInitString(&Root, Name);
    Ok = NtfsFormat(&Root, (void *)FormatCallback, TRUE, FALSE, FAKEDISK_FIXED_MEDIA, NULL, 0);
    FakeDiskRemove(&Disk);
    close(Fd);
    unlink(Img);

    CHECK(Ok, "NtfsFormat succeeded");
    CHECK(g_DoneSeen && g_DoneOk, "DONE(TRUE) reported");
    CHECK(g_MaxPercent != 1000, "progress never goes backwards");
    CHECK(g_PercentBeforeDone == 100, "PROGRESS reached 100 before DONE (last %d)", g_PercentBeforeDone);
    CHECK(!g_PercentAfterDone, "no PROGRESS after DONE");
}

int main(int argc, char *argv[])
{
    static const ULONG Sizes512[] = { 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536,
                                      131072, 262144, 524288, 1048576, 2097152 };
    unsigned i;

    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(g_Prefix, sizeof(g_Prefix), "%s", argc >= 2 ? argv[1] : "/tmp/test_format_clusters");
    g_HaveNtfs3g = system("command -v ntfsfix >/dev/null 2>&1 && command -v ntfsinfo >/dev/null 2>&1 && command -v ntfscluster >/dev/null 2>&1") == 0;
    printf("ntfs-3g oracle: %s\n", g_HaveNtfs3g ? "ntfsfix -n + ntfsinfo -m + ntfscluster -I 1" : "not installed, skipped");

    ProgressCheck();

    LayoutCheck(64ULL << 20, 4096);
    LayoutCheck(100ULL << 20, 4096);          /* Windows 7 System Reserved: MFT 8533 */
    LayoutCheck(512ULL << 20, 4096);          /* MFT 43690 */
    LayoutCheck(1ULL << 30, 4096);
    LayoutCheck(4ULL << 30, 4096);
    LayoutCheck(10ULL << 30, 4096);           /* MFT capped at 0xC0000 */
    LayoutCheck(16ULL << 30, 4096);           /* $LogFile 64 MiB */
    LayoutCheck(256ULL << 20, 512);
    LayoutCheck(1ULL << 30, 65536);
    LayoutCheck(1ULL << 30, 2097152);

    for (i = 0; i < sizeof(Sizes512) / sizeof(Sizes512[0]); i++)
        ClusterCycle(512, Sizes512[i]);

    printf("\n%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
