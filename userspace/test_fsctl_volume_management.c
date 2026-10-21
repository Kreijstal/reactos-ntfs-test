/*
 * Regression tests for volume-management FSCTLs:
 *   - FSCTL_EXTEND_VOLUME
 *   - FSCTL_MOVE_FILE
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver:
 *   - the partition grows by 1024 clusters and FSCTL_EXTEND_VOLUME extends
 *     the file system into it: the cluster count grows by at least that;
 *   - a file's extent is moved with FSCTL_MOVE_FILE to free clusters found
 *     in the volume bitmap; afterwards its first VCN maps to the target LCN,
 *     its data reads back unchanged, and the target holds it on disk.
 * The volume must stay consistent for ntfslib's checker and mount again.
 */
#include "retr_common.h"

typedef struct _TEST_VOLMGMT_ENV
{
    PDEVICE_EXTENSION Vcb;
    PFILE_OBJECT Volume;
    PFILE_OBJECT File;
    ULONGLONG SourceLcn;
    ULONGLONG TargetLcn;
    ULONG ClusterCount;
} TEST_VOLMGMT_ENV;

static NTSTATUS
TestVolMgmtInitFixture(const char *ImagePath, TEST_VOLMGMT_ENV *Env)
{
    NTSTATUS Status = MountFresh(ImagePath);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreate(&Fix, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Env->Volume, NULL);
    Env->Vcb = Fix.Vcb;
    return Status;
}

static NTSTATUS
TestVolMgmtIssueExtend(TEST_VOLMGMT_ENV *Env, ULONGLONG NewClusterCount)
{
    LONGLONG Sectors;
    NTSTATUS Status;

    /* One more sector than the clusters need: the backup boot sector. */
    Sectors = (LONGLONG)(NewClusterCount * Env->Vcb->NtfsInfo.SectorsPerCluster) + 1;
    Status = NtfsFixtureGrowPartition(&Fix, (ULONGLONG)Sectors * Env->Vcb->NtfsInfo.BytesPerSector);
    if (!NT_SUCCESS(Status))
        return Status;
    return NtfsFixtureFsctl(&Fix, Env->Volume, FSCTL_EXTEND_VOLUME, &Sectors, sizeof(Sectors), NULL, 0, NULL);
}

static NTSTATUS
TestVolMgmtCreateMovableFile(TEST_VOLMGMT_ENV *Env, ULONGLONG *SourceLcnOut, ULONG *ClusterCountOut)
{
    UCHAR Buf[sizeof(RETRIEVAL_POINTERS_BUFFER) + 8 * sizeof(LARGE_INTEGER) * 2];
    PRETRIEVAL_POINTERS_BUFFER Rp = (PVOID)Buf;
    NTSTATUS Status;

    Status = NtfsFixtureCreateFile(&Fix, L"\\movable", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING,
                                   &Env->File);
    if (NT_SUCCESS(Status))
        Status = WriteTagged(Env->File, 7, 0, 8);
    if (NT_SUCCESS(Status))
        Status = Settle(&Env->File);
    if (NT_SUCCESS(Status))
        Status = GetPointers(Env->File, 0, Rp, sizeof(Buf), NULL);
    if (NT_SUCCESS(Status) && (Rp->ExtentCount != 1 || Rp->Extents[0].Lcn.QuadPart < 0))
        Status = STATUS_UNSUCCESSFUL;
    if (NT_SUCCESS(Status))
    {
        *SourceLcnOut = (ULONGLONG)Rp->Extents[0].Lcn.QuadPart;
        *ClusterCountOut = 8;
    }
    return Status;
}

/* A free run of ClusterCount clusters, from the volume bitmap, past the
 * middle of the volume. */
static NTSTATUS
TestVolMgmtReserveTargetLcn(TEST_VOLMGMT_ENV *Env, ULONG ClusterCount, ULONGLONG *TargetLcnOut)
{
    static UCHAR Bits[1 << 16];
    PVOLUME_BITMAP_BUFFER Bitmap = (PVOLUME_BITMAP_BUFFER)Bits;
    STARTING_LCN_INPUT_BUFFER In;
    ULONGLONG Lcn, Run = 0;
    NTSTATUS Status;

    In.StartingLcn.QuadPart = 0;
    Status = NtfsFixtureFsctl(&Fix, Env->Volume, FSCTL_GET_VOLUME_BITMAP, &In, sizeof(In), Bits, sizeof(Bits), NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    for (Lcn = (ULONGLONG)Bitmap->BitmapSize.QuadPart / 2; Lcn < (ULONGLONG)Bitmap->BitmapSize.QuadPart; Lcn++)
    {
        Run = (Bitmap->Buffer[Lcn / 8] & (1 << (Lcn % 8))) ? 0 : Run + 1;
        if (Run == ClusterCount)
        {
            *TargetLcnOut = Lcn + 1 - ClusterCount;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_DISK_FULL;
}

static NTSTATUS
TestVolMgmtIssueMoveFile(TEST_VOLMGMT_ENV *Env, ULONGLONG StartingVcn, ULONGLONG TargetLcn, ULONG ClusterCount)
{
    MOVE_FILE_DATA Move;

    Move.FileHandle = NtfsFixtureHandle(Env->File);
    Move.StartingVcn.QuadPart = (LONGLONG)StartingVcn;
    Move.StartingLcn.QuadPart = (LONGLONG)TargetLcn;
    Move.ClusterCount = ClusterCount;
    return NtfsFixtureFsctl(&Fix, Env->Volume, FSCTL_MOVE_FILE, &Move, sizeof(Move), NULL, 0, NULL);
}

static int
TestExtendVolume(TEST_VOLMGMT_ENV *Env)
{
    ULONGLONG Before = Env->Vcb->NtfsInfo.ClusterCount;
    NTSTATUS Status = TestVolMgmtIssueExtend(Env, Before + 1024);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_EXTEND_VOLUME returned 0x%x\n", (unsigned)Status);
        return 1;
    }
    if (Env->Vcb->NtfsInfo.ClusterCount < Before + 1024)
    {
        fprintf(stderr, "FAIL: volume cluster count did not grow after extend\n");
        return 1;
    }
    return 0;
}

static int
TestMoveFile(TEST_VOLMGMT_ENV *Env)
{
    UCHAR Buf[sizeof(RETRIEVAL_POINTERS_BUFFER) + 64];
    PRETRIEVAL_POINTERS_BUFFER Rp = (PVOID)Buf;
    NTSTATUS Status;

    if (!NT_SUCCESS(TestVolMgmtCreateMovableFile(Env, &Env->SourceLcn, &Env->ClusterCount)))
    {
        fprintf(stderr, "FAIL: could not create movable-file fixture\n");
        return 1;
    }
    if (!NT_SUCCESS(TestVolMgmtReserveTargetLcn(Env, Env->ClusterCount, &Env->TargetLcn)))
    {
        fprintf(stderr, "FAIL: could not reserve move-file target extent\n");
        return 1;
    }
    Status = TestVolMgmtIssueMoveFile(Env, 0, Env->TargetLcn, Env->ClusterCount);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_MOVE_FILE returned 0x%x\n", (unsigned)Status);
        return 1;
    }
    if (!NT_SUCCESS(GetPointers(Env->File, 0, Rp, sizeof(Buf), NULL)) || MapVcn(Rp, 0) != (LONGLONG)Env->TargetLcn)
    {
        fprintf(stderr, "FAIL: move-file extent at %lld expected %llu\n", (long long)MapVcn(Rp, 0),
                (unsigned long long)Env->TargetLcn);
        return 1;
    }
    if (!MapMatchesDisk(Rp, 7, "moved file"))
        return 1;
    return 0;
}

int
main(int argc, char **argv)
{
    TEST_VOLMGMT_ENV Env;
    const char *ImagePath = (argc > 1) ? argv[1] : "/tmp/test_fsctl_volume_management.img";
    int rc = 1;

    memset(&Env, 0, sizeof(Env));
    if (!NT_SUCCESS(TestVolMgmtInitFixture(ImagePath, &Env)))
    {
        fprintf(stderr, "FAIL: could not initialize volume-management fixture\n");
        return 1;
    }
    if (TestExtendVolume(&Env) != 0)
        goto Cleanup;
    if (TestMoveFile(&Env) != 0)
        goto Cleanup;
    NtfsFixtureClose(&Fix, Env.File);
    NtfsFixtureClose(&Fix, Env.Volume);
    Env.File = Env.Volume = NULL;
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) || NtfsFixtureCheck(&Fix, "after extend/move") != 0 ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: volume inconsistent after extend/move\n");
        goto Cleanup;
    }
    printf("PASS: volume-management FSCTLs extended the volume and moved file extents\n");
    rc = 0;
Cleanup:
    if (Env.File) NtfsFixtureClose(&Fix, Env.File);
    if (Env.Volume) NtfsFixtureClose(&Fix, Env.Volume);
    NtfsFixtureDetach(&Fix);
    return rc;
}
