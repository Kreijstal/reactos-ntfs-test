/*
 * $LogFile-backed metadata journaling.
 *
 * The contract is the production one:
 *   - a metadata mutation must advance FILE_RECORD_HEADER.Lsn on touched
 *     records, and
 *   - the volume's $LogFile stream must change to reflect the transaction.
 * The mutation is an attribute-list migration: it rewrites the base file
 * record and allocates and persists extension records.
 *
 * ntfs-port journals through its LFS writer, which is compiled in but
 * disabled by default with no user-facing switch (as the old driver's
 * LoggingEnabled was); the test enables it on the mounted volume, the
 * volume quiesced as the writer requires.  On a volume formatted by
 * ntfslib's NtfsFormat (512-byte clusters, 1 KiB records) and mounted by the
 * driver, a file with a named non-resident stream is given 30 long hard
 * links through FileLinkInformation, which moves attributes into extension
 * records behind an $ATTRIBUTE_LIST.  Then:
 *   - the base record's LSN advanced past its value before the mutation;
 *   - every extension record named by the list carries a non-zero LSN;
 *   - the $LogFile bytes differ from before;
 *   - after a dismount the log is clean again and ntfslib's checker finds
 *     the volume consistent.
 */
#include "hl_common.h"
#include "lfswrite.h"

static NTFS_FIXTURE Fix;

static PUCHAR
ReadLog(PULONG Length)
{
    PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    PUCHAR Data = NULL;

    *Length = 0;
    if (NT_SUCCESS(ReadFileRecord(Fix.Vcb, NTFS_FILE_LOGFILE, Rec)) &&
        NT_SUCCESS(FindAttribute(Fix.Vcb, Rec, AttributeData, L"", 0, &Ctx, NULL)))
    {
        *Length = (ULONG)AttributeDataLength(Ctx->pRecord);
        Data = malloc(*Length);
        if (ReadAttribute(Fix.Vcb, Ctx, 0, (PCHAR)Data, *Length) != *Length)
            *Length = 0;
        ReleaseAttributeContext(Ctx);
    }
    free(Rec);
    return Data;
}

int
main(int argc, char **argv)
{
    const char *ImagePath = argc > 1 ? argv[1] : "/tmp/test_logfile_journaling.img";
    PFILE_RECORD_HEADER Base, Child;
    PNTFS_ATTRIBUTE_LIST_ITEM List = NULL;
    PUCHAR LogBefore, LogAfter;
    ULONG LogBeforeLen, LogAfterLen, ListLength = 0, Off, Children = 0;
    ULONGLONG Mft, BaseLsnBefore;
    PFILE_OBJECT F;
    ULONG_PTR Done;
    static UCHAR Data[4096];
    char Link[64];
    NTSTATUS Status;
    int i;

    /* 256 MiB: the formatter sizes $LogFile at 1/128 of the volume (2 MiB
     * here).  ntfs-port's writer does not recycle the log yet (no
     * checkpoint), so the 256 KiB log of a smaller volume fills, with
     * STATUS_LOG_FILE_FULL, before the thirty links are logged. */
    if (NtfsFixtureFormat(ImagePath, 256ULL << 20, 512, 512, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, ImagePath, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }

    /* The file: a named non-resident stream. */
    memset(Data, 0x4A, sizeof(Data));
    Status = HlCreateFile(&Fix, "", "journal", &Mft, NULL, 0);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreateFile(&Fix, L"\\journal:journaled", FILE_NON_DIRECTORY_FILE, &F);
    if (NT_SUCCESS(Status))
    {
        Status = NtfsFixtureWrite(&Fix, F, 0, Data, sizeof(Data), FALSE, &Done);
        NtfsFixtureClose(&Fix, F);
    }
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not create the journaled stream 0x%x\n", (unsigned)Status);
        return 1;
    }

    /* Logging on, the volume quiesced. */
    ExAcquireResourceExclusiveLite(&Fix.Vcb->IoResource, TRUE);
    ExAcquireResourceExclusiveLite(&Fix.Vcb->DirResource, TRUE);
    Status = NtfsLfsEnableWriter(Fix.Vcb->LfsWriter);
    ExReleaseResourceLite(&Fix.Vcb->DirResource);
    ExReleaseResourceLite(&Fix.Vcb->IoResource);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not enable the $LogFile writer 0x%x\n", (unsigned)Status);
        return 1;
    }

    Base = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    Child = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    CHECK(NT_SUCCESS(ReadFileRecord(Fix.Vcb, Mft, Base)), "base record readable");
    BaseLsnBefore = Base->Ntfs.Lsn;
    LogBefore = ReadLog(&LogBeforeLen);
    CHECK(LogBefore && LogBeforeLen, "$LogFile readable before the mutation");

    /* The mutation: names until the base record spills. */
    for (i = 1; i <= 30; i++)
    {
        snprintf(Link, sizeof(Link), "JournaledLongHardLinkAliasName%02d", i);
        Status = HlAddLink(&Fix, "", "journal", Link);
        CHECK(NT_SUCCESS(Status), "link %d 0x%x", i, (unsigned)Status);
    }

    CHECK(NT_SUCCESS(ReadFileRecord(Fix.Vcb, Mft, Base)), "base record readable after");
    CHECK(Base->Ntfs.Lsn > BaseLsnBefore, "base record LSN advanced (%llu -> %llu)",
          (unsigned long long)BaseLsnBefore, (unsigned long long)Base->Ntfs.Lsn);
    Status = NtfsReadAttributeList(Fix.Vcb, Base, &List, &ListLength);
    CHECK(NT_SUCCESS(Status), "the mutation built an attribute list (0x%x)", (unsigned)Status);
    for (Off = 0; NT_SUCCESS(Status) && Off + (FIELD_OFFSET(NTFS_ATTRIBUTE_LIST_ITEM, Instance) + sizeof(USHORT)) <= ListLength;)
    {
        PNTFS_ATTRIBUTE_LIST_ITEM It = (PNTFS_ATTRIBUTE_LIST_ITEM)((PUCHAR)List + Off);
        ULONGLONG Rec = It->MFTIndex & NTFS_MFT_MASK;
        if (It->Length == 0)
            break;
        if (Rec != Mft)
        {
            Children++;
            CHECK(NT_SUCCESS(ReadFileRecord(Fix.Vcb, Rec, Child)) && Child->Ntfs.Lsn != 0,
                  "extension record %llu carries an LSN", (unsigned long long)Rec);
        }
        Off += It->Length;
    }
    CHECK(Children > 0, "extension records were written");
    if (List)
        ExFreePoolWithTag(List, TAG_NTFS);
    LogAfter = ReadLog(&LogAfterLen);
    CHECK(LogAfter && LogAfterLen == LogBeforeLen && memcmp(LogBefore, LogAfter, LogBeforeLen) != 0,
          "$LogFile changed to reflect the transaction");

    Status = NtfsFixtureDismount(&Fix);
    CHECK(NT_SUCCESS(Status), "dismount 0x%x", (unsigned)Status);
    CHECK(NtfsFixtureCheck(&Fix, "after journaled migration") == 0, "volume consistent");
    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status) && !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY), "log clean again: mounts writable");
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    free(LogBefore);
    free(LogAfter);
    free(Base);
    free(Child);

    if (g_fail)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: attribute-list migration journaled (record LSNs advanced, $LogFile changed)\n");
    return 0;
}
