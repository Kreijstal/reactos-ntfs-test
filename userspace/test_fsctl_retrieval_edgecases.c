/*
 * Regression tests for retrieval-pointer and bitmap edge cases:
 *   - fragmented files
 *   - sparse files
 *   - attribute-list-backed extents
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver,
 * files are laid out through the driver and FSCTL_GET_RETRIEVAL_POINTERS is
 * issued on them; every real extent reported must name the clusters that
 * hold those VCNs on disk.  The attribute-list case is a file fragmented
 * into so many runs (written into one-cluster holes of a full volume) that
 * its $DATA mapping pairs no longer fit the base record, so the driver
 * moves $DATA to an extension record listed in an $ATTRIBUTE_LIST: the
 * extents must then be followed through the list.  FSCTL_GET_VOLUME_BITMAP must
 * show every reported cluster in use.
 */
#include "retr_common.h"

/* Upper bound on the one-cluster runs written; the test stops EXTRA_RUNS
 * after $DATA has moved to an extension record. */
#define MANY_RUNS 360
#define EXTRA_RUNS 32

static UCHAR Map[1 << 16];
static PRETRIEVAL_POINTERS_BUFFER Retrieval = (PRETRIEVAL_POINTERS_BUFFER)Map;

static int
ClustersInUse(PRETRIEVAL_POINTERS_BUFFER Rp, PFILE_OBJECT Volume, const char *Label)
{
    static UCHAR Bits[1 << 16];
    PVOLUME_BITMAP_BUFFER Bitmap = (PVOLUME_BITMAP_BUFFER)Bits;
    STARTING_LCN_INPUT_BUFFER In;
    LONGLONG Start = Rp->StartingVcn.QuadPart, Vcn;
    ULONG_PTR R;
    ULONG i;

    In.StartingLcn.QuadPart = 0;
    if (!NT_SUCCESS(NtfsFixtureFsctl(&Fix, Volume, FSCTL_GET_VOLUME_BITMAP, &In, sizeof(In), Bits, sizeof(Bits), &R)))
    {
        fprintf(stderr, "FAIL: %s: volume bitmap\n", Label);
        return 0;
    }
    for (i = 0; i < Rp->ExtentCount; i++)
    {
        for (Vcn = Start; Vcn < Rp->Extents[i].NextVcn.QuadPart && Rp->Extents[i].Lcn.QuadPart >= 0; Vcn++)
        {
            LONGLONG Lcn = Rp->Extents[i].Lcn.QuadPart + (Vcn - Start);
            if (!(Bitmap->Buffer[Lcn / 8] & (1 << (Lcn % 8))))
            {
                fprintf(stderr, "FAIL: %s: LCN %lld not in use in the volume bitmap\n", Label, (long long)Lcn);
                return 0;
            }
        }
        Start = Rp->Extents[i].NextVcn.QuadPart;
    }
    return 1;
}

static int
TestFragmentedFile(PFILE_OBJECT Volume)
{
    PFILE_OBJECT F;
    int rc = 1;

    if (!NT_SUCCESS(MakeFragmented(L"\\frag", 1, &F)))
    {
        fprintf(stderr, "FAIL: could not create fragmented file fixture\n");
        return 1;
    }
    if (!NT_SUCCESS(GetPointers(F, 0, Retrieval, sizeof(Map), NULL)))
        fprintf(stderr, "FAIL: retrieval pointers for fragmented file failed\n");
    else if (Retrieval->ExtentCount < 2 || Retrieval->Extents[0].Lcn.QuadPart < 0 ||
             Retrieval->Extents[1].Lcn.QuadPart < 0)
        fprintf(stderr, "FAIL: fragmented retrieval map did not expose both extents\n");
    else if (MapMatchesDisk(Retrieval, 1, "fragmented") && ClustersInUse(Retrieval, Volume, "fragmented"))
        rc = 0;
    NtfsFixtureClose(&Fix, F);
    return rc;
}

static int
TestSparseFile(PFILE_OBJECT Volume)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, L"\\sparse", FILE_NON_DIRECTORY_FILE |
                                            FILE_NO_INTERMEDIATE_BUFFERING, &F);
    int rc = 1;

    if (NT_SUCCESS(Status)) Status = MakeSparse(F);
    /* data in compression unit 1 only (sparse allocation is by 16-cluster
     * unit): unit 0 is a hole */
    if (NT_SUCCESS(Status)) Status = WriteTagged(F, 2, 16, 16);
    if (NT_SUCCESS(Status)) Status = Settle(&F);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not create sparse file fixture\n");
        return 1;
    }
    if (!NT_SUCCESS(GetPointers(F, 0, Retrieval, sizeof(Map), NULL)))
        fprintf(stderr, "FAIL: retrieval pointers for sparse file failed\n");
    else if (Retrieval->ExtentCount < 2 || Retrieval->Extents[0].Lcn.QuadPart != -1 ||
             Retrieval->Extents[0].NextVcn.QuadPart != 16 || Retrieval->Extents[1].Lcn.QuadPart < 0)
        fprintf(stderr, "FAIL: sparse retrieval map did not preserve hole then real extent\n");
    else if (MapMatchesDisk(Retrieval, 2, "sparse") && ClustersInUse(Retrieval, Volume, "sparse"))
        rc = 0;
    NtfsFixtureClose(&Fix, F);
    return rc;
}

/* A file of MANY_RUNS one-cluster runs: the only free space left is
 * one-cluster holes (small files alternately deleted on a volume filled
 * up), so its clusters cannot be contiguous.  Its mapping pairs then no
 * longer fit the base record. */
static NTSTATUS
WriteSmall(PCWSTR Path)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (NT_SUCCESS(Status))
    {
        Status = WriteTagged(F, 0xFD, 0, 1);
        NtfsFixtureClose(&Fix, F);
    }
    return Status;
}

static VOID
SmallName(PWCHAR Path, ULONG i)
{
    char A[32];
    int k;
    snprintf(A, sizeof(A), "\\small%04u", i);
    for (k = 0; (Path[k] = (WCHAR)A[k]) != 0; k++)
        ;
}

/* Whether base record Mft carries an $ATTRIBUTE_LIST and whether its
 * unnamed $DATA is still stored in the base record itself. */
static NTSTATUS
BaseShape(ULONGLONG Mft, PFILE_RECORD_HEADER Rec, PBOOLEAN HasList, PBOOLEAN DataInBase)
{
    PNTFS_ATTR_RECORD A;
    NTSTATUS Status = ReadFileRecord(Fix.Vcb, Mft, Rec);

    if (!NT_SUCCESS(Status))
        return Status;
    *HasList = NtfsRecordHasAttributeList(Rec);
    *DataInBase = FALSE;
    for (A = (PNTFS_ATTR_RECORD)((PUCHAR)Rec + Rec->AttributeOffset);
         A->Type != AttributeEnd && A->Length != 0;
         A = (PNTFS_ATTR_RECORD)((PUCHAR)A + A->Length))
    {
        if (A->Type == AttributeData && A->NameLength == 0)
            *DataInBase = TRUE;
    }
    return STATUS_SUCCESS;
}

static int
TestAttributeListExtent(PFILE_OBJECT Volume)
{
    PFILE_OBJECT F, Fill;
    PFILE_RECORD_HEADER Rec;
    BOOLEAN HasList = FALSE, DataInBase = TRUE;
    ULONG Written, Stop = MANY_RUNS;
    WCHAR Path[32];
    NTSTATUS Status;
    ULONG i, Chunk;
    int rc = 1;

    Status = NtfsFixtureCreateFile(&Fix, L"\\list", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (NT_SUCCESS(Status))
        NtfsFixtureClose(&Fix, F);
    for (i = 0; NT_SUCCESS(Status) && i < 2 * MANY_RUNS + 64; i++)
    {
        SmallName(Path, i);
        Status = WriteSmall(Path);
    }
    /* Everything else taken. */
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreateFile(&Fix, L"\\fill", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &Fill);
    if (NT_SUCCESS(Status))
    {
        ULONGLONG Vcn = 0;
        for (Chunk = 256; Chunk != 0; Chunk /= 2)
        {
            while (NT_SUCCESS(WriteTagged(Fill, 0xFC, Vcn, Chunk)))
                Vcn += Chunk;
        }
        NtfsFixtureClose(&Fix, Fill);
    }
    /* One-cluster holes. */
    for (i = 0; NT_SUCCESS(Status) && i < 2 * MANY_RUNS + 64; i += 2)
    {
        FILE_DISPOSITION_INFORMATION Disp = { TRUE };
        PFILE_OBJECT D;
        SmallName(Path, i);
        Status = NtfsFixtureOpen(&Fix, Path, FILE_NON_DIRECTORY_FILE, &D);
        if (NT_SUCCESS(Status))
        {
            Status = NtfsFixtureSetInformation(&Fix, D, FileDispositionInformation, &Disp, sizeof(Disp), NULL, FALSE);
            NtfsFixtureClose(&Fix, D);
        }
    }
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreate(&Fix, NULL, L"\\list", FILE_ALL_ACCESS, 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                   FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING |
                                   FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    /* Write one-cluster runs until $DATA has left the base record, then
     * EXTRA_RUNS more so the remote copy itself has grown. */
    Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    Written = 0;
    for (i = 0; NT_SUCCESS(Status) && i < MANY_RUNS; i += 8)
    {
        Status = WriteTagged(F, 5, i, 8);
        if (NT_SUCCESS(Status))
            Written = i + 8;
        if (NT_SUCCESS(Status) && !HasList)
        {
            Status = BaseShape(NtfsFixtureFcb(F)->MFTIndex, Rec, &HasList, &DataInBase);
            if (HasList)
                Stop = i + 8 + EXTRA_RUNS;
        }
        if (HasList && i + 8 >= Stop)
            break;
    }
    if (NT_SUCCESS(Status))
        Status = Settle(&F);
    if (NT_SUCCESS(Status))
        Status = BaseShape(NtfsFixtureFcb(F)->MFTIndex, Rec, &HasList, &DataInBase);
    free(Rec);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not create attribute-list-backed extent fixture (0x%x at VCN %u)\n",
                (unsigned)Status, i);
        return 1;
    }
    if (!NT_SUCCESS(GetPointers(F, 0, Retrieval, sizeof(Map), NULL)))
        fprintf(stderr, "FAIL: retrieval pointers for attribute-list file failed\n");
    else if (Retrieval->ExtentCount < Written / 2 ||
             Retrieval->Extents[Retrieval->ExtentCount - 1].NextVcn.QuadPart != Written)
        fprintf(stderr, "FAIL: attribute-list retrieval map did not follow remote extents (%u extents)\n",
                (unsigned)Retrieval->ExtentCount);
    else if (!HasList || DataInBase)
        fprintf(stderr, "FAIL: %u runs did not move $DATA out of the base record (list %d, in base %d)\n",
                (unsigned)Retrieval->ExtentCount, HasList, DataInBase);
    else if (MapMatchesDisk(Retrieval, 5, "attribute list") && ClustersInUse(Retrieval, Volume, "attribute list"))
        rc = 0;
    printf("attribute-list file: %u extents\n", (unsigned)Retrieval->ExtentCount);
    NtfsFixtureClose(&Fix, F);
    return rc;
}

int
main(int argc, char **argv)
{
    const char *ImagePath = (argc > 1) ? argv[1] : "/tmp/test_fsctl_retrieval_edgecases.img";
    PFILE_OBJECT Volume = NULL;
    int rc = 1;

    if (!NT_SUCCESS(MountFresh(ImagePath)) ||
        !NT_SUCCESS(NtfsFixtureCreate(&Fix, NULL, L"", FILE_READ_DATA | SYNCHRONIZE, 0,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                      FILE_SYNCHRONOUS_IO_NONALERT, &Volume, NULL)))
    {
        fprintf(stderr, "FAIL: could not initialize retrieval edgecase fixture\n");
        return 1;
    }
    if (TestFragmentedFile(Volume) != 0)
        goto Cleanup;
    if (TestSparseFile(Volume) != 0)
        goto Cleanup;
    if (TestAttributeListExtent(Volume) != 0)
        goto Cleanup;
    NtfsFixtureClose(&Fix, Volume);
    Volume = NULL;
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) || NtfsFixtureCheck(&Fix, "after retrieval edge cases") != 0)
    {
        fprintf(stderr, "FAIL: volume inconsistent\n");
        goto Cleanup;
    }
    printf("PASS: fragmented, sparse, and attribute-list retrieval-pointer edge cases passed\n");
    rc = 0;
Cleanup:
    if (Volume)
        NtfsFixtureClose(&Fix, Volume);
    NtfsFixtureDetach(&Fix);
    return rc;
}
