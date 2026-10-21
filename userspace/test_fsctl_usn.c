/*
 * Userspace regression tests for a working NTFS USN journal FSCTL surface.
 *
 * These tests intentionally assert the full feature contract:
 *   - FSCTL_CREATE_USN_JOURNAL creates a journal
 *   - FSCTL_QUERY_USN_JOURNAL returns stable journal metadata
 *   - metadata activity emits USN records
 *   - FSCTL_READ_USN_JOURNAL streams those records back
 *
 * This is the desired end-state behavior, not the current fallback path.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

/* A volume formatted by ntfslib's NtfsFormat and mounted by the driver
 * (ntfs_fixture); requests go through the driver's dispatch routines. */
typedef struct _TEST_USN_ENV
{
    NTFS_FIXTURE Fix;
    PFILE_OBJECT Volume;
    ULONGLONG CreatedFileRef;
} TEST_USN_ENV;

static NTSTATUS
TestUsnCreateVolumeFixture(const char *ImagePath, TEST_USN_ENV *Env)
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
    return Status;
}

/* The USN FSCTLs on a volume handle. */
static NTSTATUS
TestIssueUserFsctlUsn(TEST_USN_ENV *Env, ULONG FsControlCode, void *InputBuffer,
                      ULONG InputBufferLength, void *OutputBuffer, ULONG OutputBufferLength,
                      ULONG *BytesReturned)
{
    ULONG_PTR Returned = 0;
    NTSTATUS Status = NtfsFixtureFsctl(&Env->Fix, Env->Volume, FsControlCode, InputBuffer,
                                       InputBufferLength, OutputBuffer, OutputBufferLength,
                                       &Returned);
    *BytesReturned = (ULONG)Returned;
    return Status;
}

/* Creates \Name; its file reference (with sequence number) as USN records
 * name it. */
static NTSTATUS
TestUsnCreateFile(TEST_USN_ENV *Env, const WCHAR *Name, ULONGLONG *FileRefOut)
{
    WCHAR Path[64] = L"\\";
    FILE_INTERNAL_INFORMATION Internal;
    PFILE_OBJECT F;
    NTSTATUS Status;
    size_t n = 1, i = 0;

    while (Name[i] && n < 63)
        Path[n++] = Name[i++];
    Path[n] = 0;
    Status = NtfsFixtureCreateFile(&Env->Fix, Path, FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureQueryInformation(&Env->Fix, F, FileInternalInformation, &Internal,
                                         sizeof(Internal), NULL);
    if (NT_SUCCESS(Status))
        *FileRefOut = (ULONGLONG)Internal.IndexNumber.QuadPart;
    NtfsFixtureClose(&Env->Fix, F);
    return Status;
}

/* Renames the file FileRef (opened by file ID) to \NewName. */
static NTSTATUS
TestUsnRenameFile(TEST_USN_ENV *Env, ULONGLONG FileRef, const WCHAR *NewName)
{
    UCHAR Buf[sizeof(FILE_RENAME_INFORMATION) + 128];
    PFILE_RENAME_INFORMATION Rename = (PVOID)Buf;
    PFILE_OBJECT F;
    NTSTATUS Status;
    size_t n = 0;

    Status = NtfsFixtureOpenById(&Env->Fix, Env->Volume, FileRef, DELETE | SYNCHRONIZE, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    memset(Buf, 0, sizeof(Buf));
    Rename->FileName[n++] = L'\\';
    while (*NewName && n < 60)
        Rename->FileName[n++] = *NewName++;
    Rename->FileNameLength = (ULONG)(n * sizeof(WCHAR));
    Rename->ReplaceIfExists = FALSE;
    Rename->RootDirectory = NULL;
    Status = NtfsFixtureSetInformation(&Env->Fix, F, FileRenameInformation, Rename,
                                       FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName) +
                                       Rename->FileNameLength, NULL, FALSE);
    NtfsFixtureClose(&Env->Fix, F);
    return Status;
}

static int
TestCreateAndQueryJournal(TEST_USN_ENV *Env, PUSN_JOURNAL_DATA JournalData)
{
    CREATE_USN_JOURNAL_DATA CreateData;
    NTSTATUS Status;
    ULONG BytesReturned = 0;

    memset(&CreateData, 0, sizeof(CreateData));
    memset(JournalData, 0, sizeof(*JournalData));
    CreateData.MaximumSize = 1 << 20;
    CreateData.AllocationDelta = 1 << 16;

    Status = TestIssueUserFsctlUsn(Env,
                                   FSCTL_CREATE_USN_JOURNAL,
                                   &CreateData,
                                   sizeof(CreateData),
                                   NULL,
                                   0,
                                   &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_CREATE_USN_JOURNAL returned 0x%x\n", (unsigned)Status);
        return 1;
    }

    Status = TestIssueUserFsctlUsn(Env,
                                   FSCTL_QUERY_USN_JOURNAL,
                                   NULL,
                                   0,
                                   JournalData,
                                   sizeof(*JournalData),
                                   &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_QUERY_USN_JOURNAL returned 0x%x\n", (unsigned)Status);
        return 1;
    }

    if (BytesReturned != sizeof(*JournalData))
    {
        fprintf(stderr, "FAIL: FSCTL_QUERY_USN_JOURNAL returned wrong size %u\n", BytesReturned);
        return 1;
    }

    if (JournalData->UsnJournalID == 0 ||
        JournalData->MaximumSize != CreateData.MaximumSize ||
        JournalData->AllocationDelta != CreateData.AllocationDelta)
    {
        fprintf(stderr, "FAIL: queried USN journal metadata is inconsistent\n");
        return 1;
    }

    return 0;
}

static int
TestReadUsnAfterMetadataActivity(TEST_USN_ENV *Env, const USN_JOURNAL_DATA *JournalData)
{
    READ_USN_JOURNAL_DATA ReadData;
    UCHAR Buffer[4096];
    PUSN_RECORD Record;
    ULONGLONG NextUsn;
    NTSTATUS Status;
    ULONG BytesReturned = 0;

    if (!NT_SUCCESS(TestUsnCreateFile(Env, L"usn.txt", &Env->CreatedFileRef)))
    {
        fprintf(stderr, "FAIL: could not create USN test file\n");
        return 1;
    }
    if (!NT_SUCCESS(TestUsnRenameFile(Env, Env->CreatedFileRef, L"usn-renamed.txt")))
    {
        fprintf(stderr, "FAIL: could not rename USN test file\n");
        return 1;
    }

    memset(&ReadData, 0, sizeof(ReadData));
    memset(Buffer, 0, sizeof(Buffer));
    ReadData.StartUsn = JournalData->FirstUsn;
    ReadData.ReasonMask = 0xFFFFFFFF;
    ReadData.ReturnOnlyOnClose = 0;
    ReadData.Timeout = 0;
    ReadData.BytesToWaitFor = 0;
    ReadData.UsnJournalID = JournalData->UsnJournalID;

    Status = TestIssueUserFsctlUsn(Env,
                                   FSCTL_READ_USN_JOURNAL,
                                   &ReadData,
                                   sizeof(ReadData),
                                   Buffer,
                                   sizeof(Buffer),
                                   &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: FSCTL_READ_USN_JOURNAL returned 0x%x\n", (unsigned)Status);
        return 1;
    }

    if (BytesReturned <= sizeof(USN))
    {
        fprintf(stderr, "FAIL: USN read returned no records\n");
        return 1;
    }

    memcpy(&NextUsn, Buffer, sizeof(USN));
    if (NextUsn <= JournalData->FirstUsn)
    {
        fprintf(stderr, "FAIL: USN stream did not advance start marker\n");
        return 1;
    }

    Record = (PUSN_RECORD)(Buffer + sizeof(USN));
    if (Record->RecordLength < sizeof(USN_RECORD) ||
        Record->Usn < JournalData->FirstUsn ||
        Record->FileReferenceNumber != Env->CreatedFileRef)
    {
        fprintf(stderr, "FAIL: first USN record has inconsistent identity fields\n");
        return 1;
    }

    if ((Record->Reason & (USN_REASON_FILE_CREATE |
                           USN_REASON_RENAME_OLD_NAME |
                           USN_REASON_RENAME_NEW_NAME)) == 0)
    {
        fprintf(stderr, "FAIL: USN record did not capture expected metadata reasons\n");
        return 1;
    }

    return 0;
}

int
main(int argc, char **argv)
{
    TEST_USN_ENV Env;
    USN_JOURNAL_DATA JournalData;
    const char *ImagePath;
    int rc = 1;

    if (argc > 1)
        ImagePath = argv[1];
    else
        ImagePath = "/tmp/test_fsctl_usn.img";

    memset(&Env, 0, sizeof(Env));
    memset(&JournalData, 0, sizeof(JournalData));

    if (!NT_SUCCESS(TestUsnCreateVolumeFixture(ImagePath, &Env)))
    {
        fprintf(stderr, "FAIL: could not initialize USN FSCTL fixture\n");
        return 1;
    }

    if (TestCreateAndQueryJournal(&Env, &JournalData) != 0)
        goto Cleanup;
    if (TestReadUsnAfterMetadataActivity(&Env, &JournalData) != 0)
        goto Cleanup;

    printf("PASS: USN FSCTLs created, queried, and streamed a working NTFS change journal\n");
    rc = 0;

Cleanup:
    if (Env.Volume != NULL)
        NtfsFixtureClose(&Env.Fix, Env.Volume);
    if (Env.Fix.Vcb != NULL && !NT_SUCCESS(NtfsFixtureDismount(&Env.Fix)))
        rc = 1;
    if (rc == 0 && NtfsFixtureCheck(&Env.Fix, "after USN activity") != 0)
    {
        fprintf(stderr, "FAIL: volume inconsistent after USN activity\n");
        rc = 1;
    }
    NtfsFixtureDetach(&Env.Fix);
    return rc;
}
