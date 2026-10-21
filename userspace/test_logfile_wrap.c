/*
 * $LogFile is a circular log: the writer must recycle it.
 *
 * The old driver's emitter wrapped its write cursor back to the first record
 * page, bumping the LSN sequence number, when a record ran past the end of
 * the log.  ntfs-port's writer stopped at the end with STATUS_LOG_FILE_FULL,
 * which with logging enabled fails every later metadata update.  NTFS (and
 * LFS) reuse log space once a checkpoint has made the records in it
 * unnecessary: here, once every metadata write a record describes has
 * reached the disk.
 *
 * On a small volume formatted by ntfslib's NtfsFormat (512-byte clusters,
 * 1 KiB records; a volume this small gets 1/16 of itself,
 * a 1 MiB log) and mounted by the
 * driver, with ntfs-port's $LogFile writer enabled, files are created until
 * the log has wrapped twice.  Then:
 *   - every create succeeds;
 *   - the newest file's record carries an LSN of a sequence above 1 (the
 *     log wrapped) that names a record in the log;
 *   - after a dismount the log is clean, the volume checks consistent, and
 *     it remounts writable with every file present.
 * And the codec's reuse rule, on a two-page record area: a page whose last
 * record is at or after the oldest record still needed (OldestLsn) is never
 * overwritten (STATUS_LOG_FILE_FULL, nothing changed); once it is older,
 * the page is reused under the next sequence number.
 */
#include "hl_common.h"
#include "lfswrite.h"
#include "lfs_page.h"

#define LOG_PAGE 4096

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

/* Undo the update sequence array of one log page in place. */
static BOOLEAN
UnfixPage(PUCHAR Page)
{
    PNTFS_RECORD_HEADER Hdr = (PNTFS_RECORD_HEADER)Page;
    PUSHORT Usa = (PUSHORT)(Page + Hdr->UsaOffset);
    ULONG Sector = Fix.Vcb->NtfsInfo.BytesPerSector, i;

    if (Hdr->UsaCount != LOG_PAGE / Sector + 1)
        return FALSE;
    for (i = 1; i < Hdr->UsaCount; i++)
    {
        PUSHORT Tail = (PUSHORT)(Page + i * Sector - sizeof(USHORT));
        if (*Tail != Usa[0])
            return FALSE;
        *Tail = Usa[i];
    }
    return TRUE;
}

static UCHAR Image[6 * LOG_PAGE];
static UCHAR Stage[4 * LOG_PAGE], Scratch[2 * LOG_PAGE], RestartPage[LOG_PAGE];

/* One record per batch, each exactly a page of records long; the pages
 * the codec fills land in Image the way the writer puts them in the log. */
static ULONGLONG
Emit(PLFS_WRITE_CONTEXT Ctx, NTSTATUS *Status)
{
    static UCHAR Redo[1976], Undo[1976];
    LFS_EMIT_PARAMS Params = {0};
    ULONGLONG Lsn = 0;
    ULONG i, Offset;

    Params.RedoOperation = Params.UndoOperation = NTFS_LFS_OP_NOOP;
    Params.RedoData = Redo;
    Params.UndoData = Undo;
    Params.RedoLength = Params.UndoLength = sizeof(Redo);
    *Status = NtfsLfsEmitBatch(Ctx, &Params, 1, &Lsn);
    if (NT_SUCCESS(*Status))
    {
        for (i = 0; i < Ctx->StagedPages; i++)
            memcpy(Image + NtfsLfsStagedPageOffset(Ctx, i), Ctx->Stage + i * LOG_PAGE, LOG_PAGE);
        if (NT_SUCCESS(NtfsLfsBuildNextRestart(Ctx, FALSE, RestartPage, &Offset)))
            memcpy(Image + Offset, RestartPage, LOG_PAGE);
    }
    return Lsn;
}

/* One record per page, record pages 4 and 5 of a six-page log. */
static void
TestReuseRule(void)
{
    LFS_WRITE_CONTEXT Ctx;
    ULONGLONG L1, L2, L3, L4, Bits;
    ULONG Before;
    NTSTATUS Status;

    CHECK(NT_SUCCESS(NtfsLfsInitWriteContext(&Ctx, Fix.Vcb->NtfsInfo.BytesPerSector, sizeof(Image),
                                             LOG_PAGE, 0, Stage, 4, Scratch, sizeof(Scratch))),
          "codec: init a six-page log");
    Bits = 64 - Ctx.SeqNumberBits;
    L1 = Emit(&Ctx, &Status);
    CHECK(NT_SUCCESS(Status) && Ctx.OldestLsn == L1, "codec: first record is the oldest needed");
    L2 = Emit(&Ctx, &Status);
    CHECK(NT_SUCCESS(Status) && L2 > L1, "codec: second record on the second page");

    Before = Ctx.NextPage;
    Emit(&Ctx, &Status);
    CHECK(Status == STATUS_LOG_FILE_FULL && Ctx.NextPage == Before && Ctx.LastLsn == L2,
          "codec: no reuse while the first page's record is needed (0x%x)", (unsigned)Status);

    /* A checkpoint left the second record pending. */
    Ctx.OldestLsn = L2;
    L3 = Emit(&Ctx, &Status);
    CHECK(NT_SUCCESS(Status) && L3 > L2 && (L3 >> Bits) == (L1 >> Bits) + 1 &&
          NtfsLfsLsnToOffset(Ctx.SeqNumberBits, L3) == NtfsLfsLsnToOffset(Ctx.SeqNumberBits, L1),
          "codec: first page reused under the next sequence (0x%llx)", (unsigned long long)L3);
    Emit(&Ctx, &Status);
    CHECK(Status == STATUS_LOG_FILE_FULL && Ctx.LastLsn == L3,
          "codec: the pending record's page is preserved (0x%x)", (unsigned)Status);
    CHECK(*(PULONGLONG)(Image + 5 * LOG_PAGE + 0x20) == L2, "codec: pending record still on its page");

    /* A checkpoint with nothing pending. */
    Ctx.OldestLsn = 0;
    L4 = Emit(&Ctx, &Status);
    CHECK(NT_SUCCESS(Status) && L4 > L3 && Ctx.OldestLsn == L4,
          "codec: second page reused once nothing is pending");
}

int
main(int argc, char **argv)
{
    const char *ImagePath = argc > 1 ? argv[1] : "/tmp/test_logfile_wrap.img";
    PUCHAR Log, Page;
    ULONG LogLen, Pages, Files, i, SeqBits, Offset, OffsetBits;
    ULONGLONG Mft = 0, CurrentLsn, Seq;
    PFILE_RECORD_HEADER Rec;
    PNTFS_LFS_RESTART_AREA Area;
    PNTFS_LFS_RECORD_HEADER LogRec;
    NTSTATUS Status;
    char Name[32];

    if (NtfsFixtureFormat(ImagePath, 16ULL << 20, 512, 512, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, ImagePath, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }

    TestReuseRule();

    Log = ReadLog(&LogLen);
    if (Log == NULL || LogLen < 6 * LOG_PAGE || LogLen > (2u << 20))
    {
        fprintf(stderr, "FAIL: unexpected $LogFile size %lu\n", (unsigned long)LogLen);
        return 1;
    }
    free(Log);
    /* Files are created until the newest record is two laps past the
     * first one. */
    Pages = LogLen / LOG_PAGE - 4;
    Files = 200000;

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

    Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    OffsetBits = 64 - NtfsLfsSeqNumberBits(LogLen);
    for (i = 0, Seq = 0; i < Files; i++)
    {
        snprintf(Name, sizeof(Name), "wrap%05lu", (unsigned long)i);
        Status = HlCreateFile(&Fix, "", Name, &Mft, NULL, 0);
        if (!NT_SUCCESS(Status))
        {
            CHECK(FALSE, "create %s with logging on: 0x%x (log %lu KiB)", Name,
                  (unsigned)Status, (unsigned long)(LogLen >> 10));
            break;
        }
        if (NT_SUCCESS(ReadFileRecord(Fix.Vcb, Mft, Rec)))
        {
            if (Seq == 0)
                Seq = Rec->Ntfs.Lsn >> OffsetBits;
            else if ((Rec->Ntfs.Lsn >> OffsetBits) >= Seq + 2)
                break;
        }
    }
    free(Rec);
    Files = i < Files ? i + 1 : Files;
    printf("  %lu creates on a %lu KiB log (%lu record pages)\n", (unsigned long)Files,
           (unsigned long)(LogLen >> 10), (unsigned long)Pages);

    Log = ReadLog(&LogLen);
    CHECK(Log != NULL && LogLen != 0, "$LogFile readable");
    if (Log != NULL && LogLen != 0)
    {
        /* The newest valid restart copy: they are written alternately. */
        CHECK(*(PULONG)Log == NTFS_LOG_RESTART_MAGIC && UnfixPage(Log) &&
              *(PULONG)(Log + LOG_PAGE) == NTFS_LOG_RESTART_MAGIC && UnfixPage(Log + LOG_PAGE),
              "restart pages valid");
        Area = (PNTFS_LFS_RESTART_AREA)(Log + 0x40);
        if (((PNTFS_LFS_RESTART_AREA)(Log + LOG_PAGE + 0x40))->CurrentLsn > Area->CurrentLsn)
            Area = (PNTFS_LFS_RESTART_AREA)(Log + LOG_PAGE + 0x40);
        SeqBits = Area->SeqNumberBits;
        OffsetBits = 64 - SeqBits;
        CHECK(!(Area->Flags & NTFS_LFS_RESTART_FLAG_CLEAN), "restart area dirty while logging");
        /* The restart area is written at checkpoints; the newest record is
         * the one the newest file record names. */
        Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
        CHECK(NT_SUCCESS(ReadFileRecord(Fix.Vcb, Mft, Rec)), "newest file record readable");
        CurrentLsn = Rec->Ntfs.Lsn;
        Seq = CurrentLsn >> OffsetBits;
        Offset = (ULONG)((CurrentLsn & (((ULONGLONG)1 << OffsetBits) - 1)) << 3);
        CHECK(Seq > 3, "the log wrapped: the newest record 0x%llx has sequence %llu",
              (unsigned long long)CurrentLsn, (unsigned long long)Seq);
        CHECK(Offset >= 4 * LOG_PAGE && Offset < LogLen, "its offset 0x%lx is inside the record pages",
              (unsigned long)Offset);
        if (Offset >= 4 * LOG_PAGE && Offset < LogLen)
        {
            static UCHAR Newest[LOG_PAGE];
            ULONGLONG PageLsn = 0;
            ULONG At = (Offset / LOG_PAGE) * LOG_PAGE;

            /* The page in place, or a tail copy of it. */
            CHECK(LfsNewestPage(Log + At, Log + 2 * LOG_PAGE, Log + 3 * LOG_PAGE, At,
                                Fix.Vcb->NtfsInfo.BytesPerSector, Newest, &PageLsn),
                  "its page is a valid RCRD page");
            CHECK(PageLsn >= CurrentLsn, "page LSN 0x%llx covers it", (unsigned long long)PageLsn);
            LogRec = (PNTFS_LFS_RECORD_HEADER)(Newest + Offset % LOG_PAGE);
            CHECK(LogRec->ThisLsn == CurrentLsn, "the record there has ThisLsn 0x%llx",
                  (unsigned long long)LogRec->ThisLsn);
        }
        free(Rec);
        free(Log);
    }

    Status = NtfsFixtureDismount(&Fix);
    CHECK(NT_SUCCESS(Status), "dismount 0x%x", (unsigned)Status);
    CHECK(NtfsFixtureCheck(&Fix, "after the log wrapped") == 0, "volume consistent");
    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status) && !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY), "log clean again: mounts writable");
    if (NT_SUCCESS(Status))
    {
        for (i = 0; i < Files; i++)
        {
            snprintf(Name, sizeof(Name), "wrap%05lu", (unsigned long)i);
            Status = HlOpenName(&Fix, "", Name, NULL);
            if (!NT_SUCCESS(Status))
            {
                CHECK(FALSE, "%s present after remount: 0x%x", Name, (unsigned)Status);
                break;
            }
        }
        NtfsFixtureDismount(&Fix);
    }
    NtfsFixtureDetach(&Fix);

    if (g_fail)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: the $LogFile writer recycles a full log\n");
    return 0;
}
