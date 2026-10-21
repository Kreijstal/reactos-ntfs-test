/*
 * Fixture for test_fsctl_usn_advanced.c: a volume formatted by ntfslib's
 * NtfsFormat and mounted by the driver (ntfs_fixture); the journal is
 * created, files are created and closed, and the journal is read and
 * enumerated through the driver's own FSCTL and create/cleanup/close paths.
 */
#include <stdio.h>
#include <string.h>

#include "ntfs_fixture.h"

typedef struct _TEST_USN_ADV_ENV
{
    NTFS_FIXTURE Fix;
    PFILE_OBJECT Volume;
    ULONGLONG JournalId;
    ULONGLONG FileRef;
} TEST_USN_ADV_ENV;

NTSTATUS
TestUsnAdvInitFixture(const char *ImagePath, TEST_USN_ADV_ENV *Env)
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

NTSTATUS
TestUsnAdvCreateJournal(TEST_USN_ADV_ENV *Env, ULONGLONG MaximumSize, ULONGLONG AllocationDelta,
                        ULONGLONG *JournalIdOut)
{
    CREATE_USN_JOURNAL_DATA Create;
    USN_JOURNAL_DATA Journal;
    ULONG_PTR Got = 0;
    NTSTATUS Status;

    Create.MaximumSize = MaximumSize;
    Create.AllocationDelta = AllocationDelta;
    Status = NtfsFixtureFsctl(&Env->Fix, Env->Volume, FSCTL_CREATE_USN_JOURNAL, &Create,
                              sizeof(Create), NULL, 0, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(&Env->Fix, Env->Volume, FSCTL_QUERY_USN_JOURNAL, NULL, 0,
                              &Journal, sizeof(Journal), &Got);
    if (NT_SUCCESS(Status))
        *JournalIdOut = Journal.UsnJournalID;
    return Status;
}

NTSTATUS
TestUsnAdvCreateAndCloseFile(TEST_USN_ADV_ENV *Env, const WCHAR *Name, ULONGLONG *FileRefOut)
{
    WCHAR Path[64] = L"\\";
    FILE_INTERNAL_INFORMATION Internal;
    PFILE_OBJECT F;
    NTSTATUS Status;
    size_t n = 1;

    while (*Name && n < 63)
        Path[n++] = *Name++;
    Path[n] = 0;
    Status = NtfsFixtureCreateFile(&Env->Fix, Path, FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureQueryInformation(&Env->Fix, F, FileInternalInformation, &Internal,
                                         sizeof(Internal), NULL);
    if (NT_SUCCESS(Status))
        *FileRefOut = (ULONGLONG)Internal.IndexNumber.QuadPart;
    /* Cleanup + close: the last handle to the file goes. */
    NtfsFixtureClose(&Env->Fix, F);
    return Status;
}

NTSTATUS
TestUsnAdvEnumerate(const TEST_USN_ADV_ENV *Env, ULONGLONG StartRef, USN LowUsn, USN HighUsn,
                    void *Buffer, ULONG BufferLength, ULONG *BytesReturned)
{
    MFT_ENUM_DATA_V0 Enum;
    ULONG_PTR Got = 0;
    NTSTATUS Status;

    Enum.StartFileReferenceNumber = StartRef;
    Enum.LowUsn = LowUsn;
    Enum.HighUsn = HighUsn;
    Status = NtfsFixtureFsctl((PNTFS_FIXTURE)&Env->Fix, Env->Volume, FSCTL_ENUM_USN_DATA, &Enum,
                              sizeof(Enum), Buffer, BufferLength, &Got);
    *BytesReturned = (ULONG)Got;
    return Status;
}

NTSTATUS
TestUsnAdvReadJournal(const TEST_USN_ADV_ENV *Env, USN StartUsn, ULONG ReasonMask,
                      void *Buffer, ULONG BufferLength, ULONG *BytesReturned)
{
    READ_USN_JOURNAL_DATA_V0 Read;
    ULONG_PTR Got = 0;
    NTSTATUS Status;

    memset(&Read, 0, sizeof(Read));
    Read.StartUsn = StartUsn;
    Read.ReasonMask = ReasonMask;
    Read.UsnJournalID = Env->JournalId;
    Status = NtfsFixtureFsctl((PNTFS_FIXTURE)&Env->Fix, Env->Volume, FSCTL_READ_USN_JOURNAL, &Read,
                              sizeof(Read), Buffer, BufferLength, &Got);
    *BytesReturned = (ULONG)Got;
    return Status;
}

VOID
TestUsnAdvTeardown(TEST_USN_ADV_ENV *Env, int *rc)
{
    if (Env->Volume != NULL)
        NtfsFixtureClose(&Env->Fix, Env->Volume);
    if (Env->Fix.Vcb != NULL && !NT_SUCCESS(NtfsFixtureDismount(&Env->Fix)))
        *rc = 1;
    if (*rc == 0 && NtfsFixtureCheck(&Env->Fix, "after advanced USN") != 0)
    {
        fprintf(stderr, "FAIL: volume inconsistent after advanced USN activity\n");
        *rc = 1;
    }
    NtfsFixtureDetach(&Env->Fix);
}
