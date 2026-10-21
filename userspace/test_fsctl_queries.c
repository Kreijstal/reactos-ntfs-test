/*
 * Userspace regression tests for NTFS FSCTL query paths.
 *
 * These tests intentionally encode the happy-path behavior a working NTFS
 * implementation must provide for common filesystem control requests:
 *
 *   - FSCTL_GET_NTFS_VOLUME_DATA
 *   - FSCTL_GET_NTFS_FILE_RECORD
 *   - FSCTL_GET_VOLUME_BITMAP
 *   - FSCTL_GET_RETRIEVAL_POINTERS
 *
 * The current userspace harness does not yet link enough of fsctl.c or the
 * IRP marshalling layer to run this file as-is, but the test logic itself is
 * concrete and executable in shape rather than narrative.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

/* A volume formatted by ntfslib's NtfsFormat and mounted by the driver
 * (ntfs_fixture); the FSCTLs go through the driver's dispatch routines on a
 * volume handle, the per-file one (retrieval pointers) on the test file. */
typedef struct _TEST_FSCTL_ENV
{
    NTFS_FIXTURE Fix;
    PDEVICE_EXTENSION Vcb;
    PFILE_OBJECT Volume;
    PFILE_OBJECT File;
    ULONGLONG TestFileMft;
    ULONGLONG TestFileFirstLcn;
    ULONG TestFileClusters;
} TEST_FSCTL_ENV;

static NTSTATUS
TestFsctlCreateVolumeFixture(const char *ImagePath, TEST_FSCTL_ENV *Env)
{
    NTSTATUS Status;

    if (NtfsFixtureFormat(ImagePath, 64ULL << 20, 512, 4096, NULL) != 0)
        return STATUS_UNSUCCESSFUL;
    Status = NtfsFixtureAttach(&Env->Fix, ImagePath, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Env->Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreate(&Env->Fix, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                                   0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Env->Volume, NULL);
    Env->Vcb = Env->Fix.Vcb;
    return Status;
}

/* Creates \Name holding 16 clusters written in one request (one extent on a
 * fresh volume).  Its MFT index and first LCN come from its file record on
 * disk, not from any FSCTL under test. */
static NTSTATUS
TestFsctlCreateContiguousFile(TEST_FSCTL_ENV *Env, const WCHAR *Name, ULONGLONG *MftIndexOut,
                              ULONGLONG *FirstLcnOut, ULONG *ClustersOut)
{
    WCHAR Path[64] = L"\\";
    ULONG Clusters = 16, Bytes = Clusters * Env->Vcb->NtfsInfo.BytesPerCluster;
    PUCHAR Data = malloc(Bytes);
    PFILE_RECORD_HEADER Rec = malloc(Env->Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    LONGLONG Lcn, Count;
    ULONG_PTR Done = 0;
    NTSTATUS Status;
    size_t n = 1;

    while (*Name && n < 63)
        Path[n++] = *Name++;
    Path[n] = 0;
    memset(Data, 0x5A, Bytes);
    Status = NtfsFixtureCreateFile(&Env->Fix, Path, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING,
                                   &Env->File);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureWrite(&Env->Fix, Env->File, 0, Data, Bytes, TRUE, &Done);
    if (NT_SUCCESS(Status) && Done != Bytes)
        Status = STATUS_UNSUCCESSFUL;
    if (NT_SUCCESS(Status))
    {
        *MftIndexOut = NtfsFixtureFcb(Env->File)->MFTIndex;
        Status = ReadFileRecord(Env->Vcb, *MftIndexOut, Rec);
    }
    if (NT_SUCCESS(Status))
        Status = FindAttribute(Env->Vcb, Rec, AttributeData, L"", 0, &Ctx, NULL);
    if (NT_SUCCESS(Status))
    {
        if (!Ctx->pRecord->IsNonResident ||
            !FsRtlLookupLargeMcbEntry(&Ctx->DataRunsMCB, 0, &Lcn, &Count, NULL, NULL, NULL) ||
            Lcn < 0 || Count < Clusters)
            Status = STATUS_UNSUCCESSFUL;
        else
        {
            *FirstLcnOut = (ULONGLONG)Lcn;
            *ClustersOut = Clusters;
        }
        ReleaseAttributeContext(Ctx);
    }
    free(Rec);
    free(Data);
    return Status;
}

static NTSTATUS
TestIssueUserFsctl(TEST_FSCTL_ENV *Env, ULONG FsControlCode, void *InputBuffer,
                   ULONG InputBufferLength, void *OutputBuffer, ULONG OutputBufferLength,
                   ULONG *BytesReturned)
{
    PFILE_OBJECT Target = (FsControlCode == FSCTL_GET_RETRIEVAL_POINTERS) ? Env->File : Env->Volume;
    ULONG_PTR Returned = 0;
    NTSTATUS Status = NtfsFixtureFsctl(&Env->Fix, Target, FsControlCode, InputBuffer,
                                       InputBufferLength, OutputBuffer, OutputBufferLength,
                                       &Returned);
    *BytesReturned = (ULONG)Returned;
    return Status;
}

static int
TestGetNtfsVolumeData(TEST_FSCTL_ENV *Env)
{
    UCHAR Buffer[sizeof(NTFS_VOLUME_DATA_BUFFER) + sizeof(NTFS_EXTENDED_VOLUME_DATA)];
    PNTFS_VOLUME_DATA_BUFFER VolumeData = (PNTFS_VOLUME_DATA_BUFFER)Buffer;
    PNTFS_EXTENDED_VOLUME_DATA ExtendedData =
        (PNTFS_EXTENDED_VOLUME_DATA)(Buffer + sizeof(NTFS_VOLUME_DATA_BUFFER));
    NTSTATUS Status;
    ULONG BytesReturned = 0;

    memset(Buffer, 0, sizeof(Buffer));
    Status = TestIssueUserFsctl(Env,
                                FSCTL_GET_NTFS_VOLUME_DATA,
                                NULL,
                                0,
                                Buffer,
                                sizeof(Buffer),
                                &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_GET_NTFS_VOLUME_DATA returned 0x%x\n", (unsigned)Status);
        return 1;
    }

    if (BytesReturned < sizeof(NTFS_VOLUME_DATA_BUFFER))
    {
        fprintf(stderr, "FAIL: volume data reply too short: %u\n", BytesReturned);
        return 1;
    }

    if (VolumeData->BytesPerSector != Env->Vcb->NtfsInfo.BytesPerSector ||
        VolumeData->BytesPerCluster != Env->Vcb->NtfsInfo.BytesPerCluster ||
        VolumeData->BytesPerFileRecordSegment != Env->Vcb->NtfsInfo.BytesPerFileRecord)
    {
        fprintf(stderr, "FAIL: FSCTL_GET_NTFS_VOLUME_DATA returned inconsistent geometry\n");
        return 1;
    }

    if (VolumeData->TotalClusters.QuadPart != (LONGLONG)Env->Vcb->NtfsInfo.ClusterCount ||
        VolumeData->NumberSectors.QuadPart != (LONGLONG)Env->Vcb->NtfsInfo.SectorCount)
    {
        fprintf(stderr, "FAIL: FSCTL_GET_NTFS_VOLUME_DATA returned wrong size totals\n");
        return 1;
    }

    if (BytesReturned > sizeof(Buffer))
    {
        fprintf(stderr, "FAIL: FSCTL_GET_NTFS_VOLUME_DATA overreported reply size\n");
        return 1;
    }

    if (BytesReturned >= sizeof(NTFS_VOLUME_DATA_BUFFER) + sizeof(NTFS_EXTENDED_VOLUME_DATA))
    {
        if (ExtendedData->ByteCount != sizeof(NTFS_EXTENDED_VOLUME_DATA) ||
            ExtendedData->MajorVersion != Env->Vcb->NtfsInfo.MajorVersion ||
            ExtendedData->MinorVersion != Env->Vcb->NtfsInfo.MinorVersion)
        {
            fprintf(stderr, "FAIL: extended NTFS volume data mismatch\n");
            return 1;
        }
    }

    return 0;
}

static int
TestGetNtfsFileRecord(TEST_FSCTL_ENV *Env)
{
    struct
    {
        NTFS_FILE_RECORD_INPUT_BUFFER Input;
        UCHAR Output[FIELD_OFFSET(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer) + 4096];
    } Buffers;
    PNTFS_FILE_RECORD_OUTPUT_BUFFER Output =
        (PNTFS_FILE_RECORD_OUTPUT_BUFFER)Buffers.Output;
    PFILE_RECORD_HEADER FileRecord =
        (PFILE_RECORD_HEADER)Output->FileRecordBuffer;
    NTSTATUS Status;
    ULONG BytesReturned = 0;

    memset(&Buffers, 0, sizeof(Buffers));
    Buffers.Input.FileReferenceNumber.QuadPart = Env->TestFileMft;

    Status = TestIssueUserFsctl(Env,
                                FSCTL_GET_NTFS_FILE_RECORD,
                                &Buffers.Input,
                                sizeof(Buffers.Input),
                                Buffers.Output,
                                sizeof(Buffers.Output),
                                &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_GET_NTFS_FILE_RECORD returned 0x%x\n", (unsigned)Status);
        return 1;
    }

    if (Output->FileReferenceNumber.QuadPart != (LONGLONG)Env->TestFileMft)
    {
        fprintf(stderr, "FAIL: file record query returned wrong MFT reference %llu\n",
                (unsigned long long)Output->FileReferenceNumber.QuadPart);
        return 1;
    }

    if (Output->FileRecordLength != Env->Vcb->NtfsInfo.BytesPerFileRecord)
    {
        fprintf(stderr, "FAIL: file record query returned wrong record length %u\n",
                Output->FileRecordLength);
        return 1;
    }

    if (!(FileRecord->Flags & FRH_IN_USE))
    {
        fprintf(stderr, "FAIL: returned file record is not marked in use\n");
        return 1;
    }

    if (BytesReturned != FIELD_OFFSET(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer) +
                         Env->Vcb->NtfsInfo.BytesPerFileRecord)
    {
        fprintf(stderr, "FAIL: FSCTL_GET_NTFS_FILE_RECORD reported wrong byte count %u\n",
                BytesReturned);
        return 1;
    }

    return 0;
}

static int
TestGetVolumeBitmap(TEST_FSCTL_ENV *Env)
{
    STARTING_LCN_INPUT_BUFFER Input;
    UCHAR Buffer[sizeof(VOLUME_BITMAP_BUFFER) + 4096];   /* the whole bitmap of the 64 MiB volume */
    PVOLUME_BITMAP_BUFFER Bitmap = (PVOLUME_BITMAP_BUFFER)Buffer;
    NTSTATUS Status;
    ULONG BytesReturned = 0;
    ULONGLONG ByteIndex;
    UCHAR BitMask;

    memset(&Input, 0, sizeof(Input));
    memset(Buffer, 0, sizeof(Buffer));
    Input.StartingLcn.QuadPart = 0;

    Status = TestIssueUserFsctl(Env,
                                FSCTL_GET_VOLUME_BITMAP,
                                &Input,
                                sizeof(Input),
                                Buffer,
                                sizeof(Buffer),
                                &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_GET_VOLUME_BITMAP returned 0x%x\n", (unsigned)Status);
        return 1;
    }

    if (Bitmap->StartingLcn.QuadPart != 0)
    {
        fprintf(stderr, "FAIL: bitmap start was not rounded to zero\n");
        return 1;
    }

    if (Bitmap->BitmapSize.QuadPart < (LONGLONG)Env->Vcb->NtfsInfo.ClusterCount)
    {
        fprintf(stderr, "FAIL: bitmap size too small: %llu clusters\n",
                (unsigned long long)Bitmap->BitmapSize.QuadPart);
        return 1;
    }

    ByteIndex = Env->TestFileFirstLcn / 8;
    BitMask = (UCHAR)(1u << (Env->TestFileFirstLcn & 7));
    if ((Bitmap->Buffer[ByteIndex] & BitMask) == 0)
    {
        fprintf(stderr, "FAIL: volume bitmap did not mark test file cluster %llu allocated\n",
                (unsigned long long)Env->TestFileFirstLcn);
        return 1;
    }

    if (BytesReturned < FIELD_OFFSET(VOLUME_BITMAP_BUFFER, Buffer))
    {
        fprintf(stderr, "FAIL: bitmap bytes returned too small: %u\n", BytesReturned);
        return 1;
    }

    return 0;
}

static int
TestGetRetrievalPointers(TEST_FSCTL_ENV *Env)
{
    STARTING_VCN_INPUT_BUFFER Input;
    UCHAR Buffer[sizeof(RETRIEVAL_POINTERS_BUFFER) + 4 * sizeof(((PRETRIEVAL_POINTERS_BUFFER)0)->Extents[0])];
    PRETRIEVAL_POINTERS_BUFFER Retrieval = (PRETRIEVAL_POINTERS_BUFFER)Buffer;
    NTSTATUS Status;
    ULONG BytesReturned = 0;

    memset(&Input, 0, sizeof(Input));
    memset(Buffer, 0, sizeof(Buffer));
    Input.StartingVcn.QuadPart = 0;

    Status = TestIssueUserFsctl(Env,
                                FSCTL_GET_RETRIEVAL_POINTERS,
                                &Input,
                                sizeof(Input),
                                Buffer,
                                sizeof(Buffer),
                                &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_GET_RETRIEVAL_POINTERS returned 0x%x\n", (unsigned)Status);
        return 1;
    }

    if (Retrieval->ExtentCount == 0)
    {
        fprintf(stderr, "FAIL: retrieval-pointer query returned zero extents\n");
        return 1;
    }

    if (Retrieval->StartingVcn.QuadPart != 0)
    {
        fprintf(stderr, "FAIL: retrieval pointers returned wrong starting VCN\n");
        return 1;
    }

    if (Retrieval->Extents[0].Lcn.QuadPart != (LONGLONG)Env->TestFileFirstLcn)
    {
        fprintf(stderr, "FAIL: first retrieval extent LCN %llu != expected %llu\n",
                (unsigned long long)Retrieval->Extents[0].Lcn.QuadPart,
                (unsigned long long)Env->TestFileFirstLcn);
        return 1;
    }

    if (Retrieval->Extents[0].NextVcn.QuadPart < (LONGLONG)Env->TestFileClusters)
    {
        fprintf(stderr, "FAIL: first retrieval extent too short: next VCN %llu\n",
                (unsigned long long)Retrieval->Extents[0].NextVcn.QuadPart);
        return 1;
    }

    if (BytesReturned < FIELD_OFFSET(RETRIEVAL_POINTERS_BUFFER, Extents) +
                        sizeof(Retrieval->Extents[0]))
    {
        fprintf(stderr, "FAIL: retrieval-pointer reply too short: %u\n", BytesReturned);
        return 1;
    }

    return 0;
}

int
main(int argc, char **argv)
{
    TEST_FSCTL_ENV Env;
    const char *ImagePath;
    int rc = 1;

    if (argc > 1)
        ImagePath = argv[1];
    else
        ImagePath = "/tmp/test_fsctl_queries.img";

    memset(&Env, 0, sizeof(Env));

    if (!NT_SUCCESS(TestFsctlCreateVolumeFixture(ImagePath, &Env)))
    {
        fprintf(stderr, "FAIL: could not initialize FSCTL fixture\n");
        return 1;
    }

    if (!NT_SUCCESS(TestFsctlCreateContiguousFile(&Env,
                                                  L"fsctl.bin",
                                                  &Env.TestFileMft,
                                                  &Env.TestFileFirstLcn,
                                                  &Env.TestFileClusters)))
    {
        fprintf(stderr, "FAIL: could not create contiguous test file\n");
        return 1;
    }

    if (TestGetNtfsVolumeData(&Env) != 0)
        goto Cleanup;
    if (TestGetNtfsFileRecord(&Env) != 0)
        goto Cleanup;
    if (TestGetVolumeBitmap(&Env) != 0)
        goto Cleanup;
    if (TestGetRetrievalPointers(&Env) != 0)
        goto Cleanup;

    printf("PASS: NTFS FSCTL query paths returned coherent volume, file-record, bitmap, and retrieval data\n");
    rc = 0;

Cleanup:
    if (Env.File != NULL)
        NtfsFixtureClose(&Env.Fix, Env.File);
    if (Env.Volume != NULL)
        NtfsFixtureClose(&Env.Fix, Env.Volume);
    if (Env.Fix.Vcb != NULL && !NT_SUCCESS(NtfsFixtureDismount(&Env.Fix)))
        rc = 1;
    if (rc == 0 && NtfsFixtureCheck(&Env.Fix, "after FSCTL queries") != 0)
        rc = 1;
    NtfsFixtureDetach(&Env.Fix);
    return rc;
}
