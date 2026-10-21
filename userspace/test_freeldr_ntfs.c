/*
 * test_freeldr_ntfs - freeldr's NTFS reader (boot/freeldr/freeldr/lib/fs/ntfs.c,
 * compiled unmodified against freeldr_host/) on volumes ntfslib's NtfsFormat
 * writes with every NTFS cluster size, 512 bytes to 2 MiB.
 *
 * For each volume: NtfsMount must accept the boot sector (SectorsPerCluster
 * above 0x80 is 256 - log2, Windows 10 1709+'s form for clusters over
 * 64 KiB), find $MFT where the BPB says (a third into the volume), look
 * names up through the root's INDEX_ALLOCATION and through nested $Extend
 * directories, and read files whose data spans several clusters or sits
 * inside one large cluster:
 *   $UpCase                                    128 KiB, known content
 *   $MFTMirr                                   the first four MFT records
 *   $Extend\$RmMetadata\$TxfLog\$TxfLogContainer00000000000000000002
 *                                              2 MiB of zeros, 3 levels deep
 *
 * Usage: ./test_freeldr_ntfs [image-path]
 */
#include <freeldr.h>
#include <debug.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>

#include "lib/fs/ntfs.c"   /* -I <tree>/boot/freeldr/freeldr */

#include "fakedisk.h"

int FreeldrHostTrace = 0;
static int g_failures = 0;

#define CHECK(cond, ...)                                            \
    do {                                                            \
        if (cond) { printf("  PASS: " __VA_ARGS__); printf("\n"); } \
        else { printf("  FAIL: " __VA_ARGS__); printf("\n"); g_failures++; } \
    } while (0)

/* ---- the loader services ntfs.c calls ---- */

/* FileId 0 is the device; 1.. are files opened on it. */
static int g_Fd = -1;
static ULONGLONG g_DevPos;
static PVOID g_Specific[MAX_FDS];

ARC_STATUS ArcSeek(ULONG FileId, LARGE_INTEGER *Position, SEEKMODE SeekMode)
{
    if (FileId != 0 || SeekMode != SeekAbsolute)
        return EINVAL;
    g_DevPos = (ULONGLONG)Position->QuadPart;
    return ESUCCESS;
}

ARC_STATUS ArcRead(ULONG FileId, VOID *Buffer, ULONG N, ULONG *Count)
{
    ssize_t r;
    if (FileId != 0)
        return EINVAL;
    r = pread(g_Fd, Buffer, N, (off_t)g_DevPos);
    if (r < 0)
        return EIO;
    g_DevPos += (ULONGLONG)r;
    *Count = (ULONG)r;
    return ESUCCESS;
}

PVOID FrLdrTempAlloc(size_t Size, ULONG Tag) { (void)Tag; return malloc(Size ? Size : 1); }
VOID FrLdrTempFree(PVOID Allocation, ULONG Tag) { (void)Tag; free(Allocation); }
VOID FileSystemError(PCSTR ErrorString) { fprintf(stderr, "freeldr: %s\n", ErrorString); }
VOID FsSetDeviceSpecific(ULONG FileId, PVOID Specific) { g_Specific[FileId] = Specific; }
PVOID FsGetDeviceSpecific(ULONG FileId) { return g_Specific[FileId]; }
ULONG FsGetDeviceId(ULONG FileId) { (void)FileId; return 0; }

/* fs.c's path helpers, verbatim in behaviour */
ULONG FsGetNumPathParts(PCSTR Path)
{
    size_t i, len = strlen(Path);
    ULONG num = 0;
    for (i = 0; i < len; i++)
        if (Path[i] == '\\' || Path[i] == '/')
            num++;
    return num + 1;
}

VOID FsGetFirstNameFromPath(PCHAR Buffer, PCSTR Path)
{
    size_t i, len = strlen(Path);
    for (i = 0; i < len && Path[i] != '\\' && Path[i] != '/'; i++)
        Buffer[i] = Path[i];
    Buffer[i] = 0;
}

/* ---- test ---- */

/* Opens Path as FileId 1, reads it whole; returns its size or -1. */
static long long
ReadWhole(const char *Path, UCHAR **Out)
{
    char P[300];
    ULONG FileId = 1, Count = 0;
    FILEINFORMATION Info;
    UCHAR *Buf;

    snprintf(P, sizeof(P), "%s", Path);
    *Out = NULL;
    if (NtfsOpen(P, OpenReadOnly, &FileId) != ESUCCESS)
        return -1;
    if (NtfsGetFileInformation(FileId, &Info) != ESUCCESS)
    {
        NtfsClose(FileId);
        return -1;
    }
    Buf = malloc((size_t)Info.EndingAddress.QuadPart + 1);
    if (NtfsRead(FileId, Buf, (ULONG)Info.EndingAddress.QuadPart, &Count) != ESUCCESS ||
        Count != (ULONG)Info.EndingAddress.QuadPart)
    {
        free(Buf);
        NtfsClose(FileId);
        return -1;
    }
    NtfsClose(FileId);
    *Out = Buf;
    return Info.EndingAddress.QuadPart;
}

static void
OneVolume(const char *Img, ULONG ClusterSize)
{
    const DEVVTBL *Vtbl;
    UCHAR *Data, Mft[4096];
    long long Size;
    PNTFS_VOLUME_INFO Volume;
    long long i;
    int Zero;

    printf("\n=== %u-byte clusters ===\n", ClusterSize);
    g_Fd = open(Img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (g_Fd < 0 || ftruncate(g_Fd, 256LL << 20) != 0 ||
        FakeDiskFormatFile(g_Fd, 0, 256ULL << 20, 512, ClusterSize, NULL) != 0)
    {
        CHECK(0, "format a 256 MiB volume with %u-byte clusters", ClusterSize);
        if (g_Fd >= 0) close(g_Fd);
        unlink(Img);
        return;
    }

    Vtbl = NtfsMount(0);
    CHECK(Vtbl != NULL, "NtfsMount accepts the volume");
    if (!Vtbl)
    {
        close(g_Fd);
        unlink(Img);
        return;
    }
    Volume = NtfsVolumes[0];
    CHECK(Volume->ClusterSize == ClusterSize, "cluster size %lu", (unsigned long)Volume->ClusterSize);

    Size = ReadWhole("$UpCase", &Data);
    CHECK(Size == 131072 && Data && ((USHORT *)Data)['a'] == 'A' && ((USHORT *)Data)[0x3B1] == 0x391 &&
          ((USHORT *)Data)['A'] == 'A', "$UpCase: %lld bytes, a->A, alpha->ALPHA", Size);
    free(Data);

    Size = ReadWhole("$MFTMirr", &Data);
    CHECK(Size >= 4096 && Data &&
          pread(g_Fd, Mft, sizeof(Mft), (off_t)(Volume->BootSector.MftLocation * ClusterSize)) == sizeof(Mft) &&
          memcmp(Mft, Data, sizeof(Mft)) == 0,
          "$MFTMirr (LCN %llu) matches $MFT (LCN %llu)",
          (unsigned long long)Volume->BootSector.MftMirrorLocation,
          (unsigned long long)Volume->BootSector.MftLocation);
    free(Data);

    Size = ReadWhole("$Extend\\$RmMetadata\\$TxfLog\\$TxfLogContainer00000000000000000002", &Data);
    Zero = Data != NULL;
    for (i = 0; Data && i < Size; i++)
        if (Data[i]) { Zero = 0; break; }
    CHECK(Size == 2 * 1024 * 1024 && Zero, "3-level path: %lld bytes, all zero", Size);
    free(Data);

    CHECK(ReadWhole("$Extend\\NoSuchFile", &Data) < 0, "a missing name is not found");

    free(Volume->MasterFileTable);
    free(Volume->TemporarySector);
    free(Volume);
    NtfsVolumes[0] = NULL;
    close(g_Fd);
    unlink(Img);
}

int main(int argc, char *argv[])
{
    const char *Img = argc >= 2 ? argv[1] : "/tmp/test_freeldr_ntfs.img";
    ULONG c;

    setvbuf(stdout, NULL, _IONBF, 0);
    for (c = 512; c <= 2 * 1024 * 1024; c <<= 1)
        OneVolume(Img, c);
    printf("\n%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
