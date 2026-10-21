/*
 * $UsnJrnl records through the driver's USN FSCTLs.
 *
 * Formats a volume with ntfslib's NtfsFormat and mounts it with the driver.
 *
 *  - Without a journal, FSCTL_READ_USN_JOURNAL is STATUS_JOURNAL_NOT_ACTIVE,
 *    and file activity still succeeds (and is not recorded later).
 *  - FSCTL_CREATE_USN_JOURNAL; creating "hi.txt" then closing it records a
 *    USN_REASON_FILE_CREATE record and a close record.
 *  - FSCTL_READ_USN_JOURNAL with every reason returns, after the next-USN
 *    marker, a version 2.0 record for hi.txt (its file reference, FILE_CREATE,
 *    at least 60 bytes); one filtered on USN_REASON_CLOSE returns only records
 *    carrying CLOSE, so the create-only record is filtered out.
 *  - An output buffer too small for the USN marker is STATUS_BUFFER_TOO_SMALL.
 *  - FSCTL_ENUM_USN_DATA over every USN walks the MFT: it surfaces the
 *    journal file's own record, with Reason 0 (an enumeration record carries
 *    no reason) and the USN in its $STANDARD_INFORMATION.
 * The volume stays consistent for ntfslib's checker.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

static int g_fail = 0;
#define EXPECT(cond, msg, ...) do {                                 \
    if (!(cond)) {                                                  \
        fprintf(stderr, "FAIL[%s]: " msg "\n", __func__, ##__VA_ARGS__); \
        g_fail++;                                                   \
    }                                                               \
} while (0)

static NTFS_FIXTURE Fix;
static PFILE_OBJECT Volume;
static USN_JOURNAL_DATA Journal;
static ULONGLONG HiRef;

static NTSTATUS
Fsctl(ULONG Code, PVOID In, ULONG InLength, PVOID Out, ULONG OutLength, PULONG Returned)
{
    ULONG_PTR R = 0;
    NTSTATUS Status = NtfsFixtureFsctl(&Fix, Volume, Code, In, InLength, Out, OutLength, &R);
    if (Returned)
        *Returned = (ULONG)R;
    return Status;
}

static NTSTATUS
ReadJournal(ULONG ReasonMask, PUCHAR Buf, ULONG Length, PULONG Got)
{
    READ_USN_JOURNAL_DATA_V0 Read;

    memset(&Read, 0, sizeof(Read));
    Read.StartUsn = Journal.FirstUsn;
    Read.ReasonMask = ReasonMask;
    Read.UsnJournalID = Journal.UsnJournalID;
    return Fsctl(FSCTL_READ_USN_JOURNAL, &Read, sizeof(Read), Buf, Length, Got);
}

static NTSTATUS
CreateAndClose(PCWSTR Path, PULONGLONG Ref)
{
    FILE_INTERNAL_INFORMATION Internal;
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE, &F);

    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureQueryInformation(&Fix, F, FileInternalInformation, &Internal,
                                         sizeof(Internal), NULL);
    if (Ref)
        *Ref = (ULONGLONG)Internal.IndexNumber.QuadPart;
    NtfsFixtureClose(&Fix, F);
    return Status;
}

static void
TestNoJournalGuard(void)
{
    UCHAR Buf[256];
    READ_USN_JOURNAL_DATA_V0 Read;
    NTSTATUS Status;
    ULONG Got;

    memset(&Read, 0, sizeof(Read));
    Read.ReasonMask = 0xFFFFFFFF;
    Status = Fsctl(FSCTL_READ_USN_JOURNAL, &Read, sizeof(Read), Buf, sizeof(Buf), &Got);
    EXPECT(Status == STATUS_JOURNAL_NOT_ACTIVE, "read-without-journal = 0x%x", (unsigned)Status);
    Status = CreateAndClose(L"\\before.txt", NULL);
    EXPECT(NT_SUCCESS(Status), "activity without a journal = 0x%x", (unsigned)Status);
}

static void
TestEmitAndRead(void)
{
    CREATE_USN_JOURNAL_DATA Create;
    UCHAR Buf[4096];
    PUSN_RECORD_V2 Rec;
    ULONG Got = 0, Off, Records = 0;
    BOOLEAN SawHiCreate = FALSE, SawBefore = FALSE;
    NTSTATUS Status;

    Create.MaximumSize = 1 << 20;
    Create.AllocationDelta = 1 << 16;
    Status = Fsctl(FSCTL_CREATE_USN_JOURNAL, &Create, sizeof(Create), NULL, 0, NULL);
    EXPECT(NT_SUCCESS(Status), "create journal = 0x%x", (unsigned)Status);
    Status = Fsctl(FSCTL_QUERY_USN_JOURNAL, NULL, 0, &Journal, sizeof(Journal), &Got);
    EXPECT(NT_SUCCESS(Status) && Got == sizeof(Journal), "query journal = 0x%x", (unsigned)Status);

    Status = CreateAndClose(L"\\hi.txt", &HiRef);
    EXPECT(NT_SUCCESS(Status), "create hi.txt = 0x%x", (unsigned)Status);

    /* Everything */
    memset(Buf, 0, sizeof(Buf));
    Status = ReadJournal(0xFFFFFFFF, Buf, sizeof(Buf), &Got);
    EXPECT(NT_SUCCESS(Status), "read(full) = 0x%x", (unsigned)Status);
    EXPECT(Got > sizeof(USN), "read(full) returned only %u bytes", Got);
    Rec = (PUSN_RECORD_V2)(Buf + sizeof(USN));
    if (Got > sizeof(USN))
    {
        EXPECT(Rec->RecordLength >= 60, "first record too small (%u)", (unsigned)Rec->RecordLength);
        EXPECT(Rec->FileReferenceNumber == HiRef, "first record FileRef = 0x%llx (want 0x%llx)",
               (unsigned long long)Rec->FileReferenceNumber, (unsigned long long)HiRef);
        EXPECT((Rec->Reason & USN_REASON_FILE_CREATE) != 0, "first record Reason = 0x%x",
               (unsigned)Rec->Reason);
        EXPECT(Rec->MajorVersion == 2 && Rec->MinorVersion == 0, "version %u.%u want 2.0",
               (unsigned)Rec->MajorVersion, (unsigned)Rec->MinorVersion);
    }
    for (Off = sizeof(USN); Off + 60 <= Got; Off += Rec->RecordLength)
    {
        Rec = (PUSN_RECORD_V2)(Buf + Off);
        if (Rec->RecordLength < 60)
            break;
        if (Rec->FileReferenceNumber == HiRef && (Rec->Reason & USN_REASON_FILE_CREATE))
            SawHiCreate = TRUE;
        if (Rec->FileNameLength == 20 && !memcmp((PUCHAR)Rec + Rec->FileNameOffset, L"before.txt", 20))
            SawBefore = TRUE;
    }
    EXPECT(SawHiCreate, "hi.txt's FILE_CREATE recorded");
    EXPECT(!SawBefore, "activity from before the journal is not recorded");

    /* CLOSE only */
    memset(Buf, 0, sizeof(Buf));
    Status = ReadJournal(USN_REASON_CLOSE, Buf, sizeof(Buf), &Got);
    EXPECT(NT_SUCCESS(Status), "read(CLOSE) = 0x%x", (unsigned)Status);
    EXPECT(Got > sizeof(USN), "read(CLOSE) returned only %u bytes", Got);
    for (Off = sizeof(USN); Off + 60 <= Got; Off += Rec->RecordLength)
    {
        Rec = (PUSN_RECORD_V2)(Buf + Off);
        if (Rec->RecordLength < 60)
            break;
        Records++;
        EXPECT((Rec->Reason & USN_REASON_CLOSE) != 0, "close-filtered record Reason=0x%x", (unsigned)Rec->Reason);
    }
    EXPECT(Records >= 1, "the close record is returned");
}

static void
TestReadGuards(void)
{
    UCHAR Tiny[4];
    NTSTATUS Status;
    ULONG Got = 999;

    Status = ReadJournal(0, Tiny, sizeof(Tiny), &Got);
    EXPECT(Status == STATUS_BUFFER_TOO_SMALL, "read with small buf = 0x%x", (unsigned)Status);
    Status = ReadJournal(0, NULL, 0, &Got);
    EXPECT(Status == STATUS_BUFFER_TOO_SMALL, "read with no buf = 0x%x", (unsigned)Status);
}

static void
TestEnumerate(void)
{
    MFT_ENUM_DATA_V0 Enum;
    UCHAR Buf[8192];
    PUSN_RECORD_V2 Rec;
    ULONG Got = 0, Off;
    BOOLEAN SeenJournal = FALSE, SeenHi = FALSE;
    ULONGLONG JournalMft = Fix.Vcb->UsnJournalMftIndex;
    NTSTATUS Status;

    EXPECT(JournalMft != 0, "journal file known to the volume");
    memset(&Enum, 0, sizeof(Enum));
    Enum.StartFileReferenceNumber = 0;
    Enum.LowUsn = 0;
    Enum.HighUsn = MAXLONGLONG;
    for (;;)
    {
        memset(Buf, 0, sizeof(Buf));
        Status = Fsctl(FSCTL_ENUM_USN_DATA, &Enum, sizeof(Enum), Buf, sizeof(Buf), &Got);
        if (Status == STATUS_END_OF_FILE)
            break;
        EXPECT(NT_SUCCESS(Status), "enum = 0x%x", (unsigned)Status);
        if (!NT_SUCCESS(Status) || Got <= sizeof(USN))
            break;
        for (Off = sizeof(USN); Off + 60 <= Got; Off += Rec->RecordLength)
        {
            Rec = (PUSN_RECORD_V2)(Buf + Off);
            if (Rec->RecordLength < 60)
                break;
            EXPECT(Rec->Reason == 0, "enum record Reason=0x%x (want 0)", (unsigned)Rec->Reason);
            if ((Rec->FileReferenceNumber & 0x0000FFFFFFFFFFFFULL) == JournalMft)
                SeenJournal = TRUE;
            if (Rec->FileReferenceNumber == HiRef)
            {
                SeenHi = TRUE;
                EXPECT(Rec->Usn > 0, "hi.txt's enumeration USN is its last change (%lld)",
                       (long long)Rec->Usn);
            }
        }
        memcpy(&Enum.StartFileReferenceNumber, Buf, sizeof(USN));
    }
    EXPECT(SeenJournal, "enum surfaced the journal MFT record (%llu)", (unsigned long long)JournalMft);
    EXPECT(SeenHi, "enum surfaced hi.txt");
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_usn_workers.img";
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 64ULL << 20, 512, 4096, NULL) != 0)
        return 2;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreate(&Fix, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                                   0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Volume, NULL);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not mount/open the volume (0x%x)\n", (unsigned)Status);
        return 1;
    }

    TestNoJournalGuard();
    TestEmitAndRead();
    TestReadGuards();
    TestEnumerate();

    NtfsFixtureClose(&Fix, Volume);
    Status = NtfsFixtureDismount(&Fix);
    EXPECT(NT_SUCCESS(Status), "dismount = 0x%x", (unsigned)Status);
    EXPECT(NtfsFixtureCheck(&Fix, "after USN") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);

    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: USN journal records, filters, guards and MFT enumeration\n");
    return 0;
}
