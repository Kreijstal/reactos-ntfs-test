/*
 * FSCTL_GET_RETRIEVAL_POINTERS mapping: the walk from a stream's runs to
 * extents.
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver,
 * files are laid out through the driver itself and the FSCTL is issued on
 * them.  Each real extent reported is checked against the disk: the clusters
 * it names hold the data written at those VCNs.
 *   - fragmented runlist: two extents, StartingVcn 0, NextVcn 4 then 10
 *   - sparse-then-real: a leading hole (LCN -1) of one compression unit,
 *     then the data (a sparse stream is allocated in whole units of 16
 *     clusters, as on Windows)
 *   - StartingVcn inside a run: the map starts at or before it (the
 *     documentation lets the file system round down to the extent start) and
 *     maps that VCN to the same LCN as the full map does
 *   - StartingVcn past the end: STATUS_END_OF_FILE, nothing returned
 *   - an output buffer with room for one extent: STATUS_BUFFER_OVERFLOW and
 *     that first extent
 *   - a trailing hole: data in the first unit, a hole to the end of the
 *     allocation
 */
#include "retr_common.h"

static int g_fail_count;
#define EXPECT(cond, msg, ...) do {                              \
    if (!(cond)) {                                               \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__);       \
        g_fail_count++;                                          \
    }                                                            \
} while (0)

static UCHAR Buffer[4096];
static PRETRIEVAL_POINTERS_BUFFER Out = (PRETRIEVAL_POINTERS_BUFFER)Buffer;

static void
TestFragmented(PFILE_OBJECT F)
{
    NTSTATUS Status = GetPointers(F, 0, Out, sizeof(Buffer), NULL);
    EXPECT(Status == STATUS_SUCCESS, "fragmented: Status=0x%x", (unsigned)Status);
    EXPECT(Out->ExtentCount == 2, "fragmented: ExtentCount=%u (want 2)", (unsigned)Out->ExtentCount);
    EXPECT(Out->StartingVcn.QuadPart == 0, "fragmented: StartingVcn=%lld (want 0)",
           (long long)Out->StartingVcn.QuadPart);
    EXPECT(Out->Extents[0].NextVcn.QuadPart == 4, "fragmented: ext0.NextVcn=%lld (want 4)",
           (long long)Out->Extents[0].NextVcn.QuadPart);
    EXPECT(Out->Extents[1].NextVcn.QuadPart == 10, "fragmented: ext1.NextVcn=%lld (want 10)",
           (long long)Out->Extents[1].NextVcn.QuadPart);
    EXPECT(Out->Extents[0].Lcn.QuadPart >= 0 && Out->Extents[1].Lcn.QuadPart >= 0 &&
           Out->Extents[1].Lcn.QuadPart != Out->Extents[0].Lcn.QuadPart + 4, "fragmented: two real, separate extents");
    EXPECT(MapMatchesDisk(Out, 1, "fragmented"), "fragmented: extents point at the data");
}

/* A sparse stream is allocated in whole compression units (16 clusters,
 * 64 KiB with 4 KiB clusters, as on Windows): data in unit 1 only leaves
 * unit 0 a hole. */
#define UNIT 16

static void
TestSparse(void)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, L"\\sparse", FILE_NON_DIRECTORY_FILE |
                                            FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (NT_SUCCESS(Status)) Status = MakeSparse(F);
    if (NT_SUCCESS(Status)) Status = WriteTagged(F, 2, UNIT, UNIT);
    if (NT_SUCCESS(Status)) Status = Settle(&F);
    EXPECT(NT_SUCCESS(Status), "sparse: build 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    Status = GetPointers(F, 0, Out, sizeof(Buffer), NULL);
    EXPECT(Status == STATUS_SUCCESS, "sparse: Status=0x%x", (unsigned)Status);
    EXPECT(Out->ExtentCount == 2, "sparse: ExtentCount=%u (want 2 incl leading hole)", (unsigned)Out->ExtentCount);
    EXPECT(Out->StartingVcn.QuadPart == 0, "sparse: StartingVcn=%lld (want 0)", (long long)Out->StartingVcn.QuadPart);
    EXPECT(Out->Extents[0].Lcn.QuadPart == -1, "sparse: ext0.Lcn=%lld (want -1 hole)",
           (long long)Out->Extents[0].Lcn.QuadPart);
    EXPECT(Out->Extents[0].NextVcn.QuadPart == UNIT, "sparse: ext0.NextVcn=%lld (want %d)",
           (long long)Out->Extents[0].NextVcn.QuadPart, UNIT);
    EXPECT(Out->Extents[1].Lcn.QuadPart >= 0 && Out->Extents[1].NextVcn.QuadPart == 2 * UNIT,
           "sparse: ext1 real to %d", 2 * UNIT);
    EXPECT(MapMatchesDisk(Out, 2, "sparse"), "sparse: data extent points at the data");
    NtfsFixtureClose(&Fix, F);
}

static void
TestStraddle(PFILE_OBJECT Contiguous)
{
    static UCHAR Full[4096];
    PRETRIEVAL_POINTERS_BUFFER Rp = (PRETRIEVAL_POINTERS_BUFFER)Full;
    NTSTATUS Status = GetPointers(Contiguous, 0, Rp, sizeof(Full), NULL);

    EXPECT(Status == STATUS_SUCCESS && Rp->ExtentCount == 1, "straddle: contiguous file has one extent");
    Status = GetPointers(Contiguous, 3, Out, sizeof(Buffer), NULL);
    EXPECT(Status == STATUS_SUCCESS, "straddle: Status=0x%x", (unsigned)Status);
    EXPECT(Out->ExtentCount == 1, "straddle: ExtentCount=%u (want 1)", (unsigned)Out->ExtentCount);
    EXPECT(Out->StartingVcn.QuadPart <= 3, "straddle: StartingVcn=%lld > requested 3",
           (long long)Out->StartingVcn.QuadPart);
    EXPECT(MapVcn(Out, 3) == MapVcn(Rp, 3) && MapVcn(Out, 3) >= 0, "straddle: VCN 3 maps to %lld (full map %lld)",
           (long long)MapVcn(Out, 3), (long long)MapVcn(Rp, 3));
    EXPECT(Out->Extents[0].NextVcn.QuadPart == 10, "straddle: ext0.NextVcn=%lld (want 10)",
           (long long)Out->Extents[0].NextVcn.QuadPart);
    EXPECT(MapMatchesDisk(Out, 3, "straddle"), "straddle: extent points at the data");
}

static void
TestPastEnd(PFILE_OBJECT Contiguous)
{
    ULONG Returned = 99;
    NTSTATUS Status = GetPointers(Contiguous, 10, Out, sizeof(Buffer), &Returned);
    EXPECT(Status == STATUS_END_OF_FILE, "past-end: Status=0x%x (want STATUS_END_OF_FILE)", (unsigned)Status);
    EXPECT(Returned == 0, "past-end: BytesReturned=%u (want 0)", (unsigned)Returned);
}

static void
TestOverflow(PFILE_OBJECT Fragmented)
{
    UCHAR Small[sizeof(RETRIEVAL_POINTERS_BUFFER)];
    PRETRIEVAL_POINTERS_BUFFER S = (PRETRIEVAL_POINTERS_BUFFER)Small;
    static UCHAR Full[4096];
    PRETRIEVAL_POINTERS_BUFFER Rp = (PRETRIEVAL_POINTERS_BUFFER)Full;
    NTSTATUS Status;

    GetPointers(Fragmented, 0, Rp, sizeof(Full), NULL);
    Status = GetPointers(Fragmented, 0, S, sizeof(Small), NULL);
    EXPECT(Status == STATUS_BUFFER_OVERFLOW, "overflow: Status=0x%x (want STATUS_BUFFER_OVERFLOW)", (unsigned)Status);
    EXPECT(S->ExtentCount == 1, "overflow: ExtentCount=%u (want 1)", (unsigned)S->ExtentCount);
    EXPECT(S->Extents[0].Lcn.QuadPart == Rp->Extents[0].Lcn.QuadPart &&
           S->Extents[0].NextVcn.QuadPart == 4, "overflow: the first extent");
}

static void
TestTrailingHole(void)
{
    FILE_STANDARD_INFORMATION Std;
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, L"\\trail", FILE_NON_DIRECTORY_FILE |
                                            FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (NT_SUCCESS(Status)) Status = MakeSparse(F);
    if (NT_SUCCESS(Status)) Status = WriteTagged(F, 4, 0, UNIT);
    if (NT_SUCCESS(Status)) Status = SetEof(F, 3LL * UNIT * Cluster);
    if (NT_SUCCESS(Status)) Status = Settle(&F);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureQueryInformation(&Fix, F, FileStandardInformation, &Std, sizeof(Std), NULL);
    EXPECT(NT_SUCCESS(Status), "trailing: build 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    Status = GetPointers(F, 0, Out, sizeof(Buffer), NULL);
    EXPECT(Status == STATUS_SUCCESS, "trailing: Status=0x%x", (unsigned)Status);
    EXPECT(Out->ExtentCount == 2, "trailing: ExtentCount=%u (want 2)", (unsigned)Out->ExtentCount);
    EXPECT(Out->Extents[0].Lcn.QuadPart >= 0 && Out->Extents[0].NextVcn.QuadPart == UNIT,
           "trailing: ext0 real to %d", UNIT);
    EXPECT(Out->Extents[1].Lcn.QuadPart == -1, "trailing: ext1.Lcn=%lld (want -1 trailing hole)",
           (long long)Out->Extents[1].Lcn.QuadPart);
    EXPECT(Out->Extents[1].NextVcn.QuadPart * Cluster == Std.AllocationSize.QuadPart &&
           Out->Extents[1].NextVcn.QuadPart >= 3 * UNIT,
           "trailing: ext1.NextVcn=%lld (want the allocation, %lld clusters, >= %d)",
           (long long)Out->Extents[1].NextVcn.QuadPart, (long long)(Std.AllocationSize.QuadPart / Cluster), 3 * UNIT);
    EXPECT(MapMatchesDisk(Out, 4, "trailing"), "trailing: data extent points at the data");
    NtfsFixtureClose(&Fix, F);
}

int main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_fsctl_retrieval_worker.img";
    PFILE_OBJECT Frag, Contig;
    NTSTATUS Status;

    if (!NT_SUCCESS(MountFresh(Img)))
    {
        fprintf(stderr, "FAIL: could not initialize the volume\n");
        return 1;
    }
    Status = MakeFragmented(L"\\frag", 1, &Frag);
    EXPECT(NT_SUCCESS(Status), "build fragmented 0x%x", (unsigned)Status);
    Status = NtfsFixtureCreateFile(&Fix, L"\\contig", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING,
                                   &Contig);
    if (NT_SUCCESS(Status))
        Status = WriteTagged(Contig, 3, 0, 10);
    if (NT_SUCCESS(Status))
        Status = Settle(&Contig);
    EXPECT(NT_SUCCESS(Status), "build contiguous 0x%x", (unsigned)Status);
    if (g_fail_count)
        return 1;

    TestFragmented(Frag);
    TestSparse();
    TestStraddle(Contig);
    TestPastEnd(Contig);
    TestOverflow(Frag);
    TestTrailingHole();

    NtfsFixtureClose(&Fix, Frag);
    NtfsFixtureClose(&Fix, Contig);
    EXPECT(NT_SUCCESS(NtfsFixtureDismount(&Fix)), "dismount");
    EXPECT(NtfsFixtureCheck(&Fix, "after retrieval") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);

    if (g_fail_count == 0)
    {
        printf("PASS: retrieval pointers behaved correctly across 6 scenarios\n");
        return 0;
    }
    printf("FAIL: %d assertion(s) failed\n", g_fail_count);
    return 1;
}
