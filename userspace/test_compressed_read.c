/*
 * Reader dispatch across the three kinds of compression unit.
 *
 * A compressed stream's unit is stored one of three ways, which its runs
 * tell apart:
 *   CU0  all 16 clusters allocated  - STORED RAW: read verbatim
 *   CU1  fewer clusters, then a hole - COMPRESSED: LZNT1-decoded, the rest
 *                                      of the unit zero
 *   CU2  no cluster at all          - SPARSE HOLE: zeros
 *
 * On a volume formatted by ntfslib's NtfsFormat (512-byte clusters) and
 * mounted by the driver, a file made compressed with FSCTL_SET_COMPRESSION
 * is written with incompressible data in CU0, "ROS!ROS!" then zeros in CU1
 * and zeros in CU2.  The test checks the driver stored each unit the way
 * its content calls for (from the runs on disk), then reads through
 * IRP_MJ_READ: each unit alone, one read across all three, and a read past
 * the end of the file (STATUS_END_OF_FILE, nothing read).
 */
#include "compress_common.h"

static const char kUnit1Logical[] = "ROS!ROS!";

static NTFS_FIXTURE Fix;
static ULONG Cluster, UnitClusters, UnitBytes;
static int g_failures;

#define EXPECT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        g_failures++; \
    } \
} while (0)

static ULONG
AllocatedInUnit(PFILE_OBJECT F, ULONG Unit)
{
    ULONG c, n = 0;
    LONGLONG Lcn;

    for (c = 0; c < UnitClusters; c++)
    {
        CcDataLayout(&Fix, F, (ULONGLONG)Unit * UnitClusters + c, NULL, NULL, &Lcn, NULL);
        if (Lcn >= 0)
            n++;
    }
    return n;
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_compressed_read.img";
    PUCHAR Image, Out;
    PFILE_OBJECT F;
    ULONG_PTR Done;
    ULONG i, Seed = 12345;
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 32ULL << 20, 512, 512, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not initialize the volume\n");
        return 1;
    }
    Cluster = Fix.Vcb->NtfsInfo.BytesPerCluster;
    UnitClusters = 16;
    UnitBytes = UnitClusters * Cluster;

    Image = calloc(3, UnitBytes);
    Out = malloc(3 * UnitBytes);
    for (i = 0; i < UnitBytes; i++)        /* CU0: incompressible */
    {
        Seed = Seed * 1103515245 + 12345;
        Image[i] = (UCHAR)(Seed >> 16);
    }
    memcpy(Image + UnitBytes, kUnit1Logical, sizeof(kUnit1Logical) - 1);   /* CU1 */

    Status = CcCreateCompressed(&Fix, L"\\cu", &F);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureWrite(&Fix, F, 0, Image, 3 * UnitBytes, FALSE, &Done);
    if (!NT_SUCCESS(Status) || Done != 3 * UnitBytes)
    {
        fprintf(stderr, "FAIL: could not write the compressed file 0x%x\n", (unsigned)Status);
        return 1;
    }
    /* Reread everything from the disk, not from anything the open kept. */
    NtfsFixtureClose(&Fix, F);
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) || !NT_SUCCESS(NtfsFixtureMount(&Fix)) ||
        !NT_SUCCESS(NtfsFixtureOpen(&Fix, L"\\cu", FILE_NON_DIRECTORY_FILE, &F)))
    {
        fprintf(stderr, "FAIL: remount\n");
        return 1;
    }

    /* How the driver stored each unit */
    EXPECT(AllocatedInUnit(F, 0) == UnitClusters, "CU0 stored raw (all 16 clusters)");
    i = AllocatedInUnit(F, 1);
    EXPECT(i > 0 && i < UnitClusters, "CU1 stored compressed (some clusters, then a hole)");
    EXPECT(AllocatedInUnit(F, 2) == 0, "CU2 is a hole");

    /* 1. raw CU */
    memset(Out, 0xEE, UnitBytes);
    Status = NtfsFixtureRead(&Fix, F, 0, Out, UnitBytes, FALSE, &Done);
    EXPECT(Status == STATUS_SUCCESS && Done == UnitBytes, "raw CU read returns the full CU");
    EXPECT(memcmp(Out, Image, UnitBytes) == 0, "raw CU bytes match");

    /* 2. compressed CU */
    memset(Out, 0xEE, UnitBytes);
    Status = NtfsFixtureRead(&Fix, F, UnitBytes, Out, UnitBytes, FALSE, &Done);
    EXPECT(Status == STATUS_SUCCESS && Done == UnitBytes, "compressed CU read returns the full CU");
    EXPECT(memcmp(Out, kUnit1Logical, sizeof(kUnit1Logical) - 1) == 0, "compressed CU head decodes to 'ROS!ROS!'");
    for (i = sizeof(kUnit1Logical) - 1; i < UnitBytes && Out[i] == 0; i++)
        ;
    EXPECT(i == UnitBytes, "compressed CU tail zero-filled");

    /* 3. sparse CU */
    memset(Out, 0x77, UnitBytes);
    Status = NtfsFixtureRead(&Fix, F, 2 * UnitBytes, Out, UnitBytes, FALSE, &Done);
    EXPECT(Status == STATUS_SUCCESS && Done == UnitBytes, "sparse CU returns the full CU");
    for (i = 0; i < UnitBytes && Out[i] == 0; i++)
        ;
    EXPECT(i == UnitBytes, "sparse CU zero-filled");

    /* 4. one read across raw + compressed + sparse */
    memset(Out, 0xFF, 3 * UnitBytes);
    Status = NtfsFixtureRead(&Fix, F, 0, Out, 3 * UnitBytes, FALSE, &Done);
    EXPECT(Status == STATUS_SUCCESS && Done == 3 * UnitBytes, "cross-unit read returns the full span");
    EXPECT(memcmp(Out, Image, 3 * UnitBytes) == 0, "cross-unit image matches");

    /* 5. past EOF */
    Done = 0xdeadbeef;
    Status = NtfsFixtureRead(&Fix, F, 100 * (LONGLONG)UnitBytes, Out, 64, FALSE, &Done);
    EXPECT(Status == STATUS_END_OF_FILE, "read past EOF is STATUS_END_OF_FILE");
    EXPECT(Done == 0, "read past EOF reads nothing");

    NtfsFixtureClose(&Fix, F);
    EXPECT(NT_SUCCESS(NtfsFixtureDismount(&Fix)), "dismount");
    EXPECT(NtfsFixtureCheck(&Fix, "after compressed reads") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);
    free(Image);
    free(Out);

    if (g_failures == 0)
    {
        printf("PASS: compressed reader dispatch (raw/compressed/sparse units)\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_failures);
    return 1;
}
