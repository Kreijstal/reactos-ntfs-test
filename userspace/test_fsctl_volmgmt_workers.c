/*
 * FSCTL_MOVE_FILE / FSCTL_EXTEND_VOLUME, run by run and bit by bit.
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver:
 *
 *   MOVE_FILE (the run surgery of the moved stream, checked with
 *   FSCTL_GET_RETRIEVAL_POINTERS; every extent must still hold its data):
 *   - middle split: VCN 2..4 of a 10-cluster run moved -> 3 runs
 *     [0..2 old][2..5 target][5..10 old+5]
 *   - full: all 8 clusters of a run moved -> 1 run at the target
 *   - prefix: VCN 0..2 of a 10-cluster run moved -> 2 runs
 *   - a range reaching past the end of the stream is refused
 *     (STATUS_INVALID_PARAMETER) and moves nothing
 *   - a sparse hole is not relocatable (STATUS_INVALID_PARAMETER)
 *   - a range across two runs moves both pieces (MS docs: the VCN range
 *     moves, whatever its runs)
 *
 *   EXTEND_VOLUME (the volume bitmap, from FSCTL_GET_VOLUME_BITMAP):
 *   - every cluster in use before the extend is still in use
 *   - every cluster the extend added is free
 *   - the bitmap covers the new cluster count, and the new clusters are
 *     allocatable (a file can be written past the old end)
 */
#include "retr_common.h"

static int g_fail_count;
#define EXPECT(cond, msg, ...) do {                              \
    if (!(cond)) {                                               \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__);       \
        g_fail_count++;                                          \
    }                                                            \
} while (0)

static PFILE_OBJECT Volume;
static UCHAR Map[8192];
static PRETRIEVAL_POINTERS_BUFFER Rp = (PRETRIEVAL_POINTERS_BUFFER)Map;
static UCHAR Bits[1 << 16];
static PVOLUME_BITMAP_BUFFER Bitmap = (PVOLUME_BITMAP_BUFFER)Bits;

static NTSTATUS
ReadBitmap(void)
{
    STARTING_LCN_INPUT_BUFFER In;
    In.StartingLcn.QuadPart = 0;
    return NtfsFixtureFsctl(&Fix, Volume, FSCTL_GET_VOLUME_BITMAP, &In, sizeof(In), Bits, sizeof(Bits), NULL);
}

static int
InUse(ULONGLONG Lcn)
{
    return (Bitmap->Buffer[Lcn / 8] >> (Lcn % 8)) & 1;
}

static ULONGLONG
FreeRun(ULONG Count)
{
    ULONGLONG Lcn, Run = 0;
    if (!NT_SUCCESS(ReadBitmap()))
        return 0;
    for (Lcn = (ULONGLONG)Bitmap->BitmapSize.QuadPart / 2; Lcn < (ULONGLONG)Bitmap->BitmapSize.QuadPart; Lcn++)
    {
        Run = InUse(Lcn) ? 0 : Run + 1;
        if (Run == Count)
            return Lcn + 1 - Count;
    }
    return 0;
}

static NTSTATUS
Move(PFILE_OBJECT F, ULONGLONG Vcn, ULONGLONG Lcn, ULONG Count)
{
    MOVE_FILE_DATA M;
    M.FileHandle = NtfsFixtureHandle(F);
    M.StartingVcn.QuadPart = (LONGLONG)Vcn;
    M.StartingLcn.QuadPart = (LONGLONG)Lcn;
    M.ClusterCount = Count;
    return NtfsFixtureFsctl(&Fix, Volume, FSCTL_MOVE_FILE, &M, sizeof(M), NULL, 0, NULL);
}

static PFILE_OBJECT
NewFile(PCWSTR Path, ULONG Id, ULONG Clusters)
{
    PFILE_OBJECT F = NULL;
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (NT_SUCCESS(Status))
        Status = WriteTagged(F, Id, 0, Clusters);
    if (NT_SUCCESS(Status))
        Status = Settle(&F);
    EXPECT(NT_SUCCESS(Status), "create a %u-cluster file 0x%x", Clusters, (unsigned)Status);
    return NT_SUCCESS(Status) ? F : NULL;
}

/* The map must be exactly these runs: (NextVcn, Lcn) pairs. */
static void
ExpectRuns(PFILE_OBJECT F, ULONG Id, const char *Label, ULONG N, const LONGLONG *NextVcn, const LONGLONG *Lcn)
{
    NTSTATUS Status = GetPointers(F, 0, Rp, sizeof(Map), NULL);
    ULONG i;

    EXPECT(Status == STATUS_SUCCESS, "%s: retrieval 0x%x", Label, (unsigned)Status);
    EXPECT(Rp->ExtentCount == N, "%s: Runs=%u (want %u)", Label, (unsigned)Rp->ExtentCount, N);
    for (i = 0; i < N && i < Rp->ExtentCount; i++)
        EXPECT(Rp->Extents[i].NextVcn.QuadPart == NextVcn[i] && Rp->Extents[i].Lcn.QuadPart == Lcn[i],
               "%s: run %u = (next %lld, lcn %lld), want (next %lld, lcn %lld)", Label, i,
               (long long)Rp->Extents[i].NextVcn.QuadPart, (long long)Rp->Extents[i].Lcn.QuadPart,
               (long long)NextVcn[i], (long long)Lcn[i]);
    EXPECT(MapMatchesDisk(Rp, Id, Label), "%s: every extent holds its data", Label);
}

static LONGLONG
FirstLcn(PFILE_OBJECT F)
{
    return NT_SUCCESS(GetPointers(F, 0, Rp, sizeof(Map), NULL)) ? MapVcn(Rp, 0) : -2;
}

static void
TestMiddleSplit(void)
{
    PFILE_OBJECT F = NewFile(L"\\mid", 11, 10);
    LONGLONG L = F ? FirstLcn(F) : -1, T = (LONGLONG)FreeRun(3);
    LONGLONG Next[3] = { 2, 5, 10 }, Lcn[3] = { L, T, L + 5 };
    NTSTATUS Status;

    if (!F) return;
    Status = Move(F, 2, (ULONGLONG)T, 3);
    EXPECT(Status == STATUS_SUCCESS, "middle-split: Status=0x%x", (unsigned)Status);
    ExpectRuns(F, 11, "middle-split", 3, Next, Lcn);
    NtfsFixtureClose(&Fix, F);
}

static void
TestFullRun(void)
{
    PFILE_OBJECT F = NewFile(L"\\full", 12, 8);
    LONGLONG T = (LONGLONG)FreeRun(8);
    LONGLONG Next[1] = { 8 }, Lcn[1] = { T };
    NTSTATUS Status;

    if (!F) return;
    Status = Move(F, 0, (ULONGLONG)T, 8);
    EXPECT(Status == STATUS_SUCCESS, "full: Status=0x%x", (unsigned)Status);
    ExpectRuns(F, 12, "full", 1, Next, Lcn);
    NtfsFixtureClose(&Fix, F);
}

static void
TestPrefix(void)
{
    PFILE_OBJECT F = NewFile(L"\\prefix", 13, 10);
    LONGLONG L = F ? FirstLcn(F) : -1, T = (LONGLONG)FreeRun(3);
    LONGLONG Next[2] = { 3, 10 }, Lcn[2] = { T, L + 3 };
    NTSTATUS Status;

    if (!F) return;
    Status = Move(F, 0, (ULONGLONG)T, 3);
    EXPECT(Status == STATUS_SUCCESS, "prefix: Status=0x%x", (unsigned)Status);
    ExpectRuns(F, 13, "prefix", 2, Next, Lcn);
    NtfsFixtureClose(&Fix, F);
}

static void
TestPastEnd(void)
{
    PFILE_OBJECT F = NewFile(L"\\short", 14, 4);
    LONGLONG L = F ? FirstLcn(F) : -1, T = (LONGLONG)FreeRun(8);
    LONGLONG Next[1] = { 4 }, Lcn[1] = { L };
    NTSTATUS Status;

    if (!F) return;
    Status = Move(F, 2, (ULONGLONG)T, 5);
    EXPECT(Status == STATUS_INVALID_PARAMETER, "past-end: Status=0x%x (want STATUS_INVALID_PARAMETER)",
           (unsigned)Status);
    ExpectRuns(F, 14, "past-end (unchanged)", 1, Next, Lcn);
    NtfsFixtureClose(&Fix, F);
}

static void
TestSparseSource(void)
{
    PFILE_OBJECT F = NULL;
    LONGLONG T = (LONGLONG)FreeRun(2);
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, L"\\holey", FILE_NON_DIRECTORY_FILE |
                                            FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (NT_SUCCESS(Status)) Status = MakeSparse(F);
    /* data in compression unit 1 only: unit 0 (VCN 0..15) is a hole */
    if (NT_SUCCESS(Status)) Status = WriteTagged(F, 15, 16, 16);
    if (NT_SUCCESS(Status)) Status = Settle(&F);
    EXPECT(NT_SUCCESS(Status), "sparse: build 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status)) return;
    Status = Move(F, 1, (ULONGLONG)T, 2);
    EXPECT(Status == STATUS_INVALID_PARAMETER, "sparse: Status=0x%x (want STATUS_INVALID_PARAMETER)",
           (unsigned)Status);
    NtfsFixtureClose(&Fix, F);
}

static void
TestAcrossRuns(void)
{
    PFILE_OBJECT F;
    LONGLONG T;
    NTSTATUS Status;

    if (!NT_SUCCESS(MakeFragmented(L"\\across", 16, &F)))
    {
        EXPECT(0, "across: build");
        return;
    }
    T = (LONGLONG)FreeRun(5);
    Status = Move(F, 2, (ULONGLONG)T, 5);
    EXPECT(Status == STATUS_SUCCESS, "across: Status=0x%x", (unsigned)Status);
    EXPECT(NT_SUCCESS(GetPointers(F, 0, Rp, sizeof(Map), NULL)) && MapVcn(Rp, 2) == T && MapVcn(Rp, 6) == T + 4,
           "across: VCN 2..6 now at the target");
    EXPECT(MapMatchesDisk(Rp, 16, "across"), "across: every extent holds its data");
    NtfsFixtureClose(&Fix, F);
}

static void
TestExtendBitmap(void)
{
    static UCHAR Before[1 << 16];
    ULONGLONG OldCount = Fix.Vcb->NtfsInfo.ClusterCount, NewCount, Lcn;
    LONGLONG Sectors;
    PFILE_OBJECT F;
    NTSTATUS Status;

    EXPECT(NT_SUCCESS(ReadBitmap()), "bitmap before extend");
    memcpy(Before, Bits, sizeof(Bits));
    Sectors = (LONGLONG)((OldCount + 1000) * Fix.Vcb->NtfsInfo.SectorsPerCluster) + 1;
    Status = NtfsFixtureGrowPartition(&Fix, (ULONGLONG)Sectors * Fix.Vcb->NtfsInfo.BytesPerSector);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureFsctl(&Fix, Volume, FSCTL_EXTEND_VOLUME, &Sectors, sizeof(Sectors), NULL, 0, NULL);
    EXPECT(Status == STATUS_SUCCESS, "extend: Status=0x%x", (unsigned)Status);
    NewCount = Fix.Vcb->NtfsInfo.ClusterCount;
    EXPECT(NewCount >= OldCount + 1000, "extend: %llu clusters (was %llu)", (unsigned long long)NewCount,
           (unsigned long long)OldCount);
    EXPECT(NT_SUCCESS(ReadBitmap()), "bitmap after extend");
    EXPECT((ULONGLONG)Bitmap->BitmapSize.QuadPart == NewCount, "bitmap covers %lld clusters (want %llu)",
           (long long)Bitmap->BitmapSize.QuadPart, (unsigned long long)NewCount);
    for (Lcn = 0; Lcn < OldCount; Lcn++)
        if (((Before[FIELD_OFFSET(VOLUME_BITMAP_BUFFER, Buffer) + Lcn / 8] >> (Lcn % 8)) & 1) && !InUse(Lcn))
        {
            EXPECT(0, "extend: old in-use LCN %llu lost", (unsigned long long)Lcn);
            break;
        }
    for (Lcn = OldCount; Lcn < NewCount; Lcn++)
        if (InUse(Lcn))
        {
            EXPECT(0, "extend: new LCN %llu not free", (unsigned long long)Lcn);
            break;
        }
    /* The new clusters can be allocated: a file bigger than all the free
     * space the volume had before the extend. */
    {
        ULONGLONG FreeBefore = 0;
        for (Lcn = 0; Lcn < OldCount; Lcn++)
            FreeBefore += !((Before[FIELD_OFFSET(VOLUME_BITMAP_BUFFER, Buffer) + Lcn / 8] >> (Lcn % 8)) & 1);
        F = NewFile(L"\\big", 17, (ULONG)(FreeBefore + 200));
        EXPECT(F != NULL, "a file of %llu clusters, past the old free space", (unsigned long long)FreeBefore + 200);
        if (F)
        {
            ULONG i;
            BOOLEAN Beyond = FALSE;
            EXPECT(NT_SUCCESS(GetPointers(F, 0, Rp, sizeof(Map), NULL)), "big file map");
            for (i = 0; i < Rp->ExtentCount; i++)
            {
                LONGLONG Start = i ? Rp->Extents[i - 1].NextVcn.QuadPart : Rp->StartingVcn.QuadPart;
                if (Rp->Extents[i].Lcn.QuadPart >= 0 &&
                    (ULONGLONG)(Rp->Extents[i].Lcn.QuadPart + Rp->Extents[i].NextVcn.QuadPart - Start) > OldCount)
                    Beyond = TRUE;
            }
            EXPECT(Beyond, "big file uses the added clusters");
            NtfsFixtureClose(&Fix, F);
        }
    }
}

int main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_fsctl_volmgmt_workers.img";

    if (!NT_SUCCESS(MountFresh(Img)) ||
        !NT_SUCCESS(NtfsFixtureCreate(&Fix, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, 0,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                      FILE_SYNCHRONOUS_IO_NONALERT, &Volume, NULL)))
    {
        fprintf(stderr, "FAIL: could not initialize the volume\n");
        return 1;
    }
    TestMiddleSplit();
    TestFullRun();
    TestPrefix();
    TestPastEnd();
    TestSparseSource();
    TestAcrossRuns();
    TestExtendBitmap();
    NtfsFixtureClose(&Fix, Volume);
    EXPECT(NT_SUCCESS(NtfsFixtureDismount(&Fix)), "dismount");
    EXPECT(NtfsFixtureCheck(&Fix, "after move/extend") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);

    if (g_fail_count == 0)
    {
        printf("PASS: MOVE_FILE run surgery and EXTEND_VOLUME bitmap growth\n");
        return 0;
    }
    printf("FAIL: %d assertion(s) failed\n", g_fail_count);
    return 1;
}
