/*
 * Regression tests for compressed unnamed-$DATA across multiple compression
 * units and for sparse+compressed interaction.
 *
 * A compression unit of a compressed NTFS stream is 16 clusters (unit 4);
 * its LZNT1 data is in 4 KiB chunks.  On a volume formatted by ntfslib's
 * NtfsFormat and mounted by the driver, with files made compressed by
 * FSCTL_SET_COMPRESSION and read/written through IRP_MJ_READ/IRP_MJ_WRITE:
 *
 *  multi-unit: "WineWineWine" in unit 0, "ROS!ROS!" at the start of unit 1;
 *   both read back with zeros between them, each unit is stored compressed
 *   (a cluster, then a hole); an 8-byte write into unit 1 ("ROS!EDIT")
 *   reads back and leaves unit 0 untouched.
 *  sparse+compressed: unit 0 holds data and unit 1 is a hole (the file is
 *   extended past it); the hole reads as zeros; a 4-byte write into the hole
 *   ("tail") reads back, with the rest of that unit zero, and unit 0 intact.
 * Every state is also read back after a remount, and the volume stays
 * consistent for ntfslib's checker.
 */
#include "compress_common.h"

static const UCHAR kUnit0Logical[] = "WineWineWine";
static const UCHAR kUnit1Logical[] = "ROS!ROS!";

static NTFS_FIXTURE Fix;
static ULONG UnitBytes;

static int
ReadCompare(PFILE_OBJECT F, const UCHAR *Expected, ULONG Length, const char *Label)
{
    PUCHAR Got = calloc(1, Length);
    ULONG_PTR Done = 0;
    NTSTATUS Status = NtfsFixtureRead(&Fix, F, 0, Got, Length, FALSE, &Done);
    int ok = 1;

    if (!NT_SUCCESS(Status) || Done != Length)
    {
        fprintf(stderr, "FAIL: %s: read 0x%x returned %lu\n", Label, (unsigned)Status, (unsigned long)Done);
        ok = 0;
    }
    else
        ok = ExpectEqual(Got, Expected, Length, Label);
    free(Got);
    return ok;
}

static int
UnitStoredCompressed(PFILE_OBJECT F, ULONG UnitIndex, const char *Label)
{
    ULONG Clusters = UnitBytes / Fix.Vcb->NtfsInfo.BytesPerCluster;
    LONGLONG First, Last;

    CcDataLayout(&Fix, F, (ULONGLONG)UnitIndex * Clusters, NULL, NULL, &First, NULL);
    CcDataLayout(&Fix, F, (ULONGLONG)UnitIndex * Clusters + Clusters - 1, NULL, NULL, &Last, NULL);
    if (First < 0 || Last != -1)
    {
        fprintf(stderr, "FAIL: %s: unit %u not stored compressed (first lcn %lld, last %lld)\n",
                Label, UnitIndex, (long long)First, (long long)Last);
        return 0;
    }
    return 1;
}

static NTSTATUS
Reopen(PFILE_OBJECT *F, PCWSTR Path)
{
    NtfsFixtureClose(&Fix, *F);
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) || NtfsFixtureCheck(&Fix, "remount") != 0)
        return STATUS_UNSUCCESSFUL;
    if (!NT_SUCCESS(NtfsFixtureMount(&Fix)))
        return STATUS_UNSUCCESSFUL;
    return NtfsFixtureOpen(&Fix, Path, FILE_NON_DIRECTORY_FILE, F);
}

static int
TestMultiUnitReadWrite(void)
{
    ULONG Length = UnitBytes + 32;
    PUCHAR Expected = calloc(1, Length);
    PFILE_OBJECT F;
    ULONG_PTR Done;
    NTSTATUS Status;
    int rc = 1;

    memcpy(Expected, kUnit0Logical, sizeof(kUnit0Logical) - 1);
    memcpy(Expected + UnitBytes, kUnit1Logical, sizeof(kUnit1Logical) - 1);
    Status = CcCreateCompressed(&Fix, L"\\multi", &F);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureWrite(&Fix, F, 0, Expected, Length, FALSE, &Done);
    if (!NT_SUCCESS(Status) || Done != Length)
    {
        fprintf(stderr, "FAIL: could not write the multi-unit compressed file 0x%x\n", (unsigned)Status);
        goto out;
    }
    if (!ReadCompare(F, Expected, Length, "initial multi-unit logical read") ||
        !UnitStoredCompressed(F, 0, "multi-unit") || !UnitStoredCompressed(F, 1, "multi-unit"))
        goto out;

    memcpy(Expected + UnitBytes, "ROS!EDIT", 8);
    Status = NtfsFixtureWrite(&Fix, F, UnitBytes, "ROS!EDIT", 8, FALSE, &Done);
    if (!NT_SUCCESS(Status) || Done != 8)
    {
        fprintf(stderr, "FAIL: compressed write into second compression unit failed 0x%x written=%lu\n",
                (unsigned)Status, (unsigned long)Done);
        goto out;
    }
    if (!ReadCompare(F, Expected, Length, "logical read after multi-unit write"))
        goto out;
    if (!NT_SUCCESS(Reopen(&F, L"\\multi")) || !ReadCompare(F, Expected, Length, "multi-unit after remount"))
        goto out;
    rc = 0;
out:
    NtfsFixtureClose(&Fix, F);
    free(Expected);
    return rc;
}

static int
TestSparseCompressedInteraction(void)
{
    ULONG Length = 2 * UnitBytes;
    PUCHAR Expected = calloc(1, Length);
    FILE_END_OF_FILE_INFORMATION Eof;
    PFILE_OBJECT F;
    ULONG_PTR Done;
    LONGLONG Lcn;
    NTSTATUS Status;
    int rc = 1;

    memcpy(Expected, kUnit0Logical, sizeof(kUnit0Logical) - 1);
    Status = CcCreateCompressed(&Fix, L"\\sparse", &F);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureWrite(&Fix, F, 0, Expected, UnitBytes, FALSE, &Done);
    Eof.EndOfFile.QuadPart = Length;
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureSetInformation(&Fix, F, FileEndOfFileInformation, &Eof, sizeof(Eof), NULL, FALSE);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not build the sparse+compressed file 0x%x\n", (unsigned)Status);
        goto out;
    }
    CcDataLayout(&Fix, F, UnitBytes / Fix.Vcb->NtfsInfo.BytesPerCluster, NULL, NULL, &Lcn, NULL);
    if (Lcn != -1)
        fprintf(stderr, "note: extending a compressed file allocated unit 1 (lcn %lld)\n", (long long)Lcn);
    if (!ReadCompare(F, Expected, Length, "initial sparse+compressed logical image"))
        goto out;

    memcpy(Expected + UnitBytes + 20, "tail", 4);
    Status = NtfsFixtureWrite(&Fix, F, UnitBytes + 20, "tail", 4, FALSE, &Done);
    if (!NT_SUCCESS(Status) || Done != 4)
    {
        fprintf(stderr, "FAIL: compressed write into sparse tail failed 0x%x written=%lu\n",
                (unsigned)Status, (unsigned long)Done);
        goto out;
    }
    if (!ReadCompare(F, Expected, Length, "sparse+compressed logical image after write") ||
        !UnitStoredCompressed(F, 1, "sparse+compressed"))
        goto out;
    if (!NT_SUCCESS(Reopen(&F, L"\\sparse")) ||
        !ReadCompare(F, Expected, Length, "sparse+compressed after remount"))
        goto out;
    rc = 0;
out:
    NtfsFixtureClose(&Fix, F);
    free(Expected);
    return rc;
}

int
main(int argc, char **argv)
{
    const char *Path = (argc > 1) ? argv[1] : "/tmp/test_compressed_multiunit.img";
    int rc = 1;

    if (NtfsFixtureFormat(Path, 64ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Path, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not initialize compressed fixture\n");
        return 1;
    }
    UnitBytes = 16 * Fix.Vcb->NtfsInfo.BytesPerCluster;
    if (TestMultiUnitReadWrite() != 0)
        goto Cleanup;
    if (TestSparseCompressedInteraction() != 0)
        goto Cleanup;
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) || NtfsFixtureCheck(&Fix, "after compression") != 0)
    {
        fprintf(stderr, "FAIL: volume inconsistent after compressed I/O\n");
        goto Cleanup;
    }
    printf("PASS: compressed multi-unit and sparse+compressed interactions behaved correctly\n");
    rc = 0;
Cleanup:
    NtfsFixtureDetach(&Fix);
    return rc;
}
