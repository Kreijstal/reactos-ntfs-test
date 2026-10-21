/*
 * Regression tests for advanced $UsnJrnl behavior:
 *   - enumeration
 *   - close-record emission
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

/* Shared with test_fsctl_usn_advanced_fixture.c, which implements the
 * fixture entry points over ntfs_fixture (NtfsFormat + the driver's own
 * mount and dispatch routines). */
typedef struct _TEST_USN_ADV_ENV
{
    NTFS_FIXTURE Fix;
    PFILE_OBJECT Volume;
    ULONGLONG JournalId;
    ULONGLONG FileRef;
} TEST_USN_ADV_ENV;

extern VOID TestUsnAdvTeardown(TEST_USN_ADV_ENV *Env, int *rc);

extern NTSTATUS TestUsnAdvInitFixture(const char *ImagePath, TEST_USN_ADV_ENV *Env);
extern NTSTATUS TestUsnAdvCreateJournal(TEST_USN_ADV_ENV *Env,
                                        ULONGLONG MaximumSize,
                                        ULONGLONG AllocationDelta,
                                        ULONGLONG *JournalIdOut);
extern NTSTATUS TestUsnAdvCreateAndCloseFile(TEST_USN_ADV_ENV *Env,
                                             const WCHAR *Name,
                                             ULONGLONG *FileRefOut);
extern NTSTATUS TestUsnAdvEnumerate(const TEST_USN_ADV_ENV *Env,
                                    ULONGLONG StartRef,
                                    USN LowUsn,
                                    USN HighUsn,
                                    void *Buffer,
                                    ULONG BufferLength,
                                    ULONG *BytesReturned);
extern NTSTATUS TestUsnAdvReadJournal(const TEST_USN_ADV_ENV *Env,
                                      USN StartUsn,
                                      ULONG ReasonMask,
                                      void *Buffer,
                                      ULONG BufferLength,
                                      ULONG *BytesReturned);

static int
TestEnumeration(TEST_USN_ADV_ENV *Env)
{
    UCHAR Buffer[8192];
    ULONG BytesReturned = 0;
    NTSTATUS Status;
    USN_RECORD *Record;
    ULONG Offset;
    int SeenTarget = 0;

    memset(Buffer, 0, sizeof(Buffer));
    Status = TestUsnAdvEnumerate(Env, 0, 0, MAXLONGLONG, Buffer, sizeof(Buffer), &BytesReturned);
    if (!NT_SUCCESS(Status) || BytesReturned <= sizeof(ULONGLONG))
    {
        fprintf(stderr, "FAIL: USN enumeration failed 0x%x bytes=%u\n",
                (unsigned)Status, BytesReturned);
        return 1;
    }

    /* Walk every synthesised record; we want the one matching our file. */
    for (Offset = sizeof(ULONGLONG); Offset + sizeof(USN_RECORD) <= BytesReturned; )
    {
        Record = (USN_RECORD *)(Buffer + Offset);
        if (Record->RecordLength < sizeof(USN_RECORD))
            break;
        if (Record->FileReferenceNumber == Env->FileRef)
        {
            SeenTarget = 1;
            break;
        }
        Offset += Record->RecordLength;
    }

    if (!SeenTarget)
    {
        fprintf(stderr, "FAIL: USN enumeration did not surface created file ref %llu\n",
                (unsigned long long)Env->FileRef);
        return 1;
    }

    return 0;
}

static int
TestCloseRecord(TEST_USN_ADV_ENV *Env)
{
    UCHAR Buffer[4096];
    ULONG BytesReturned = 0;
    NTSTATUS Status;
    USN_RECORD *Record;
    ULONG Offset;
    int SeenClose = 0;

    memset(Buffer, 0, sizeof(Buffer));
    Status = TestUsnAdvReadJournal(Env, 0, USN_REASON_CLOSE | USN_REASON_FILE_CREATE,
                                   Buffer, sizeof(Buffer), &BytesReturned);
    if (!NT_SUCCESS(Status) || BytesReturned <= sizeof(USN))
    {
        fprintf(stderr, "FAIL: advanced USN read failed 0x%x bytes=%u\n",
                (unsigned)Status, BytesReturned);
        return 1;
    }

    /* Scan for a CLOSE record matching our file.  Record boundaries
     * follow RecordLength; header is the first 8 bytes (NextUsn). */
    for (Offset = sizeof(USN); Offset + sizeof(USN_RECORD) <= BytesReturned; )
    {
        Record = (USN_RECORD *)(Buffer + Offset);
        if (Record->RecordLength < sizeof(USN_RECORD))
            break;
        if (Record->FileReferenceNumber == Env->FileRef &&
            (Record->Reason & USN_REASON_CLOSE) != 0)
        {
            SeenClose = 1;
            break;
        }
        Offset += Record->RecordLength;
    }

    if (!SeenClose)
    {
        fprintf(stderr, "FAIL: USN stream did not emit a close record for our file\n");
        return 1;
    }

    return 0;
}

int
main(int argc, char **argv)
{
    TEST_USN_ADV_ENV Env;
    const char *ImagePath;
    int rc = 1;

    ImagePath = (argc > 1) ? argv[1] : "/tmp/test_fsctl_usn_advanced.img";
    memset(&Env, 0, sizeof(Env));

    if (!NT_SUCCESS(TestUsnAdvInitFixture(ImagePath, &Env)))
    {
        fprintf(stderr, "FAIL: could not initialize advanced USN fixture\n");
        return 1;
    }
    if (!NT_SUCCESS(TestUsnAdvCreateJournal(&Env, 1 << 20, 1 << 16, &Env.JournalId)))
    {
        fprintf(stderr, "FAIL: could not create advanced USN journal\n");
        return 1;
    }
    if (!NT_SUCCESS(TestUsnAdvCreateAndCloseFile(&Env, L"close.txt", &Env.FileRef)))
    {
        fprintf(stderr, "FAIL: could not create/close advanced USN test file\n");
        return 1;
    }
    if (TestEnumeration(&Env) != 0)
        goto Cleanup;
    if (TestCloseRecord(&Env) != 0)
        goto Cleanup;

    printf("PASS: USN enumeration and close-record behavior matched expectations\n");
    rc = 0;

Cleanup:
    TestUsnAdvTeardown(&Env, &rc);
    return rc;
}
