/*
 * Write-side $LogFile emission tests (Kreijstal/reactos#34, Phase 2 slice 1).
 *
 * Exercises the standalone emission layer in drivers/filesystems/ntfs/lfs.c:
 *
 *   - NtfsLfsMakeLsn / NtfsLfsLsnToOffset : LSN encode/decode round-trip.
 *   - NtfsLfsBuildRestartPage             : a built RSTR page parses through
 *                                           an independent reader of the
 *                                           documented layout.
 *   - NtfsLfsInitWriteContext             : lays down 2 CLEAN RSTR + RCRD pages.
 *   - NtfsLfsFormatRecord                 : header + redo + undo serialisation.
 *   - NtfsLfsEmitBatch                    : packs records into the tail page,
 *                                           stages each page it fills, USA-
 *                                           stamped; the tail page goes to the
 *                                           two tail-copy pages in turn.  The
 *                                           pages round-trip through an
 *                                           independent RCRD reader and the
 *                                           payload survives the USA fixup.
 *
 * No disk I/O.  Pure in-memory codec test, matching test_lfsparse.c's shape.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The fixture provides the disk entry points the driver units reference;
 * nothing here mounts a volume: the codec runs on an in-memory image. */
#include "ntfs_fixture.h"
#include "lfswrite.h"

#define PAGE_BYTES     4096
#define SECTOR_BYTES    512
#define IMG_PAGES         8
#define IMG_BYTES   (PAGE_BYTES * IMG_PAGES)
/* LFS 1.1: two restart pages, then two tail-copy pages, then log records. */
#define FIRST_RCRD  (PAGE_BYTES * 4)

static int g_failures = 0;

#define EXPECT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        g_failures++; \
    } \
} while (0)

/* The Phase-0 parsers apply the USA fixup IN PLACE (they mutate the page,
 * restoring each sector tail to its saved word).  In the live driver each
 * parse reads a fresh copy off disk; in this in-memory harness we must copy
 * the page before parsing so the live image keeps its stamped USA for the
 * next emit.  These wrappers parse a scratch copy. */
static UCHAR g_scratch[PAGE_BYTES];

/* An independent reader of the documented layouts (libfsntfs, NTFS
 * $LogFile): it undoes the update sequence array of a copy of the page and
 * reads the fields where the format puts them.  The driver's own restart
 * parser is static to lfsparse.c (exercised through the mount gate by
 * test_lfs_version / test_lfsparse); RCRD pages have no reader in the
 * driver at all. */
static NTSTATUS
FixupCopy(const UCHAR *Page, const char *Magic)
{
    USHORT UsaOffset, UsaCount, i;

    memcpy(g_scratch, Page, PAGE_BYTES);
    if (memcmp(g_scratch, Magic, 4) != 0)
        return STATUS_FILE_CORRUPT_ERROR;
    memcpy(&UsaOffset, g_scratch + 4, 2);
    memcpy(&UsaCount, g_scratch + 6, 2);
    if (UsaCount != PAGE_BYTES / SECTOR_BYTES + 1 || UsaOffset + 2u * UsaCount > SECTOR_BYTES - 2)
        return STATUS_FILE_CORRUPT_ERROR;
    for (i = 1; i < UsaCount; i++)
    {
        PUCHAR Tail = g_scratch + i * SECTOR_BYTES - 2;
        if (memcmp(Tail, g_scratch + UsaOffset, 2) != 0)
            return STATUS_FILE_CORRUPT_ERROR;
        memcpy(Tail, g_scratch + UsaOffset + 2 * i, 2);
    }
    return STATUS_SUCCESS;
}

/* First record of an RCRD page: at the page's data offset 0x40. */
static NTSTATUS ParseRcrdCopy(PDEVICE_EXTENSION Vcb, const UCHAR *Page,
                              PNTFS_LFS_RECORD_HEADER *FirstOut)
{
    NTSTATUS Status = FixupCopy(Page, "RCRD");
    (void)Vcb;
    *FirstOut = NULL;
    if (NT_SUCCESS(Status) && ((PNTFS_LFS_RECORD_HEADER)(g_scratch + 0x40))->ThisLsn != 0)
        *FirstOut = (PNTFS_LFS_RECORD_HEADER)(g_scratch + 0x40);
    return Status;
}

/* Restart area of an RSTR page: at the RestartOffset of header 0x18. */
static NTSTATUS ParseRstrCopy(PDEVICE_EXTENSION Vcb, const UCHAR *Page,
                              PNTFS_LFS_RESTART_AREA Out, PULONG OffOut)
{
    NTSTATUS Status = FixupCopy(Page, "RSTR");
    USHORT Off;
    ULONG SystemPage, LogPage;

    (void)Vcb;
    if (!NT_SUCCESS(Status))
        return Status;
    memcpy(&SystemPage, g_scratch + 0x10, 4);
    memcpy(&LogPage, g_scratch + 0x14, 4);
    memcpy(&Off, g_scratch + 0x18, 2);
    if (SystemPage != PAGE_BYTES || LogPage != PAGE_BYTES || (Off & 7) || Off + sizeof(*Out) > PAGE_BYTES)
        return STATUS_FILE_CORRUPT_ERROR;
    memcpy(Out, g_scratch + Off, sizeof(*Out));
    if (OffOut)
        *OffOut = Off;
    return STATUS_SUCCESS;
}

static void InitVcb(PDEVICE_EXTENSION Vcb)
{
    memset(Vcb, 0, sizeof(*Vcb));
    Vcb->Identifier.Type = NTFS_TYPE_VCB;
    Vcb->Identifier.Size = sizeof(NTFS_TYPE_VCB);
    Vcb->NtfsInfo.BytesPerSector = SECTOR_BYTES;
    Vcb->NtfsInfo.SectorsPerCluster = 8;
    Vcb->NtfsInfo.BytesPerCluster = SECTOR_BYTES * 8;
}

/* --- Tests -------------------------------------------------------------- */

static void TestSeqNumberBits(void)
{
    /* SeqNumberBits = 67 - bit_length(FileSize) (ntfs-3g formula, confirmed
     * against /usr/include/ntfs-3g/logfile.h RESTART_AREA::seq_number_bits).
     * NOT the hardcoded 0x2D the slice-1 layer used. */
    EXPECT(NtfsLfsSeqNumberBits(0x200000ULL) == 0x2D,
           "2 MiB log -> 45 (matches the historical hardcode)");
    EXPECT(NtfsLfsSeqNumberBits(0x400000ULL) == 0x2C,
           "4 MiB log -> 44");
    EXPECT(NtfsLfsSeqNumberBits(0x8000ULL) == 51,
           "32 KiB log -> 51 (would have been WRONG with a hardcoded 0x2D)");
    /* bit_length(0x8000=2^15) = 16, 67-16 = 51. */
    EXPECT(NtfsLfsSeqNumberBits(0x1000000ULL) == 42,
           "16 MiB log -> 42");
}

static void TestLsnRoundtrip(void)
{
    ULONG bits = 0x2D;                       /* SeqNumberBits the layer uses */
    ULONGLONG lsn;
    ULONG off;

    /* offset 0x2030, seq 1 -> encode -> decode offset back. */
    lsn = NtfsLfsMakeLsn(bits, 1, 0x2030);
    off = NtfsLfsLsnToOffset(bits, lsn);
    EXPECT(off == 0x2030, "LSN encode/decode preserves byte offset");

    /* A different offset yields a different LSN (monotone within a seq). */
    EXPECT(NtfsLfsMakeLsn(bits, 1, 0x2038) > NtfsLfsMakeLsn(bits, 1, 0x2030),
           "later offset yields larger LSN within a sequence");

    /* A higher sequence number yields a larger LSN regardless of offset. */
    EXPECT(NtfsLfsMakeLsn(bits, 2, 0x40) > NtfsLfsMakeLsn(bits, 1, 0x10000),
           "higher sequence dominates the LSN ordering");

    /* Offset 0 / seq 0 is the canonical "no record" LSN. */
    EXPECT(NtfsLfsMakeLsn(bits, 0, 0) == 0, "zero seq + zero offset == LSN 0");
}

static void TestBuildRestartParses(void)
{
    NTFS_VCB Vcb;
    UCHAR Page[PAGE_BYTES];
    NTFS_LFS_RESTART_AREA Out;
    ULONG RestartOff = 0;
    NTSTATUS Status;

    InitVcb(&Vcb);

    /* Build a CLEAN restart page and run it through the Phase-0 parser. */
    Status = NtfsLfsBuildRestartPage(&Vcb, Page, PAGE_BYTES,
                                     (ULONGLONG)IMG_BYTES, 0, 0, TRUE);
    EXPECT(Status == STATUS_SUCCESS, "BuildRestartPage(clean) succeeds");

    Status = ParseRstrCopy(&Vcb, Page, &Out, &RestartOff);
    EXPECT(Status == STATUS_SUCCESS, "built clean RSTR parses through Phase-0");
    EXPECT(RestartOff == 0x40, "restart-area offset is 0x40");
    EXPECT((Out.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) != 0, "CLEAN flag present");
    EXPECT(Out.LastLsnDataLength == 0, "clean landmark: LastLsnDataLength 0");
    EXPECT(Out.CurrentLsn == 0, "clean landmark: CurrentLsn 0");
    EXPECT(Out.RestartAreaLength == sizeof(NTFS_LFS_RESTART_AREA) + sizeof(NTFS_LFS_CLIENT_RECORD),
           "RestartAreaLength covers the area and its one client record");

    /* A dirty restart page parses but carries the dirty landmark. */
    Status = NtfsLfsBuildRestartPage(&Vcb, Page, PAGE_BYTES,
                                     (ULONGLONG)IMG_BYTES,
                                     0x123456789ABCDEF0ULL, 0x40, FALSE);
    EXPECT(Status == STATUS_SUCCESS, "BuildRestartPage(dirty) succeeds");
    Status = ParseRstrCopy(&Vcb, Page, &Out, NULL);
    EXPECT(Status == STATUS_SUCCESS, "built dirty RSTR parses through Phase-0");
    EXPECT((Out.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) == 0,
           "dirty page lacks CLEAN flag");
    EXPECT(Out.LastLsnDataLength == 0x40, "dirty landmark LastLsnDataLength echoes");
    EXPECT(Out.CurrentLsn == 0x123456789ABCDEF0ULL, "dirty CurrentLsn echoes");
}

static UCHAR g_Stage[8 * PAGE_BYTES];
static UCHAR g_ScratchRec[3 * PAGE_BYTES];

static NTSTATUS InitCtx(LFS_WRITE_CONTEXT *Ctx, ULONGLONG LastLsn)
{
    return NtfsLfsInitWriteContext(Ctx, SECTOR_BYTES, IMG_BYTES, PAGE_BYTES, LastLsn,
                                   g_Stage, 8, g_ScratchRec, sizeof(g_ScratchRec));
}

/* What the writer does with a batch and a force: its staged pages, the
 * tail page's copy (to the tail-copy pages in turn), then the next restart
 * copy, land in the log (here an in-memory image). */
static ULONG g_TailSlot;
static USHORT g_TailUsn;

static NTSTATUS EmitInto(UCHAR *Img, LFS_WRITE_CONTEXT *Ctx, const LFS_EMIT_PARAMS *P,
                         ULONG Count, PULONGLONG Lsns)
{
    ULONG i, Offset;
    NTSTATUS Status = NtfsLfsEmitBatch(Ctx, P, Count, Lsns);

    if (!NT_SUCCESS(Status))
        return Status;
    for (i = 0; i < Ctx->StagedPages; i++)
        memcpy(Img + NtfsLfsStagedPageOffset(Ctx, i), Ctx->Stage + i * PAGE_BYTES, PAGE_BYTES);
    if (NtfsLfsTailHasRecords(Ctx))
    {
        NtfsLfsBuildTailCopy(Ctx, Ctx->Tail, Ctx->NextPage, ++g_TailUsn, g_scratch);
        memcpy(Img + (2 + g_TailSlot) * PAGE_BYTES, g_scratch, PAGE_BYTES);
        g_TailSlot ^= 1;
    }
    Status = NtfsLfsBuildNextRestart(Ctx, FALSE, g_scratch, &Offset);
    if (NT_SUCCESS(Status))
        memcpy(Img + Offset, g_scratch, PAGE_BYTES);
    return Status;
}

static void TestInitContext(void)
{
    LFS_WRITE_CONTEXT Ctx;
    ULONG Bits;
    NTSTATUS Status;

    Status = InitCtx(&Ctx, 0);
    EXPECT(Status == STATUS_SUCCESS, "InitWriteContext succeeds");
    EXPECT(Ctx.FirstRcrdOffset == PAGE_BYTES * 4, "first RCRD page after 2 RSTR and 2 tail copies (LFS 1.1)");
    EXPECT(Ctx.NextPage == PAGE_BYTES * 4 && Ctx.TailUsed == 0x40, "the tail is the first record page, empty");
    EXPECT(Ctx.LastLsn == 0, "no records emitted yet");
    EXPECT(Ctx.CurrentSeqNumber == 2, "a new log starts at sequence 2");

    /* A session continues past the LSN the restart area named, and past
     * pages a crashed session may have written a lap ahead of it. */
    Bits = NtfsLfsSeqNumberBits(IMG_BYTES);
    Status = InitCtx(&Ctx, NtfsLfsMakeLsn(Bits, 5, PAGE_BYTES * 6 + 0x40));
    EXPECT(Status == STATUS_SUCCESS && Ctx.CurrentSeqNumber == 7, "next session is sequence 7");
    EXPECT(InitCtx(&Ctx, 0) == STATUS_SUCCESS &&
           NtfsLfsInitWriteContext(&Ctx, SECTOR_BYTES, PAGE_BYTES * 5, PAGE_BYTES, 0,
                                   g_Stage, 8, g_ScratchRec, sizeof(g_ScratchRec)) != STATUS_SUCCESS,
           "a log without two record pages is refused");
}

static void TestFormatRecord(void)
{
    LFS_WRITE_CONTEXT Ctx;
    UCHAR Buf[256];
    LFS_EMIT_PARAMS P;
    PNTFS_LFS_RECORD_HEADER Rec;
    ULONG RecLen = 0;
    NTSTATUS Status;
    static const UCHAR Redo[12] = { 1,2,3,4,5,6,7,8,9,10,11,12 };
    static const UCHAR Undo[6]  = { 0xA0,0xA1,0xA2,0xA3,0xA4,0xA5 };

    Status = InitCtx(&Ctx, 0);
    EXPECT(Status == STATUS_SUCCESS, "init for FormatRecord");

    memset(&P, 0, sizeof(P));
    P.RedoOperation = NTFS_LFS_OP_UPDATE_RESIDENT_VALUE;
    P.UndoOperation = NTFS_LFS_OP_UPDATE_RESIDENT_VALUE;
    P.RedoData = Redo; P.RedoLength = sizeof(Redo);
    P.UndoData = Undo; P.UndoLength = sizeof(Undo);
    P.TransactionId = 0x77;
    P.TargetAttribute = 5;
    P.AttributeFlags = NTFS_LFS_ACTS_ON_MFT;

    Status = NtfsLfsFormatRecord(&Ctx, &P, 0xABCDEF, 0xABCD00, Buf, sizeof(Buf), &RecLen);
    EXPECT(Status == STATUS_SUCCESS, "FormatRecord succeeds");

    Rec = (PNTFS_LFS_RECORD_HEADER)Buf;
    EXPECT(Rec->ThisLsn == 0xABCDEF, "ThisLsn stamped");
    EXPECT(Rec->ClientPreviousLsn == 0xABCD00, "ClientPreviousLsn chains to the previous record");
    EXPECT(Rec->ClientId == 1 && Rec->Alignment == 0, "client: sequence 1, index 0 (NTFS)");
    EXPECT(Rec->RecordType == NTFS_LFS_RECTYPE_NORMAL, "standard record");
    EXPECT(Rec->RedoOperation == NTFS_LFS_OP_UPDATE_RESIDENT_VALUE, "RedoOp set");
    EXPECT(Rec->UndoOperation == NTFS_LFS_OP_UPDATE_RESIDENT_VALUE, "UndoOp set");
    /* RedoOffset/UndoOffset are relative to the client data, which starts
     * after the 0x30-byte LFS record header (dfir_ntfs NTFSLogRecord,
     * libfsntfs).  Redo abs = 0x50 (0x30 generic + 0x20 attr sub-header) ->
     * 0x20; undo abs = align_up(0x50 + 12, 8) = 0x60 -> 0x30. */
    EXPECT(Rec->RedoOffset == 0x50 - 0x30, "redo offset relative to the client data");
    EXPECT(Rec->RedoLength == sizeof(Redo), "redo length");
    EXPECT(Rec->UndoOffset == 0x60 - 0x30, "undo offset relative to the client data");
    EXPECT(Rec->UndoLength == sizeof(Undo), "undo length");
    EXPECT(Rec->TransactionId == 0x77, "transaction id");
    EXPECT(Rec->TargetAttribute == 5, "target attribute");
    EXPECT(Rec->Alignment2 == NTFS_LFS_ACTS_ON_MFT, "attribute flags (ntfs-3g ACTS_ON_MFT)");
    /* Absolute payload positions: redo @ 0x50, undo @ 0x60. */
    EXPECT(memcmp(Buf + 0x50, Redo, sizeof(Redo)) == 0,
           "redo payload bytes copied");
    EXPECT(memcmp(Buf + 0x60, Undo, sizeof(Undo)) == 0,
           "undo payload bytes copied");
    /* ClientDataLength = (0x60 - 0x30) + 6 = 0x36 */
    EXPECT(Rec->ClientDataLength == (0x60 - 0x30) + sizeof(Undo),
           "ClientDataLength accounts for sub-header + alignment + undo");
    EXPECT(RecLen == NtfsLfsRecordLength(sizeof(Redo), sizeof(Undo), 0), "record length helper agrees");

    /* Buffer-too-small path. */
    Status = NtfsLfsFormatRecord(&Ctx, &P, 1, 0, Buf, 8, &RecLen);
    EXPECT(Status == STATUS_BUFFER_TOO_SMALL, "tiny buffer rejected");
}

static void TestEmitRoundtrip(void)
{
    LFS_WRITE_CONTEXT Ctx;
    UCHAR *Img, *Before;
    LFS_EMIT_PARAMS P[2];
    PNTFS_LFS_RECORD_HEADER First = NULL, Second;
    NTFS_LFS_RESTART_AREA Primary, Backup;
    NTSTATUS Status;
    ULONGLONG Lsn1 = 0, Lsn2 = 0, Pair[2];
    static const UCHAR Redo[16] = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                                    0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
    static const UCHAR Undo[16] = { 0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,
                                    0x28,0x29,0x2A,0x2B,0x2C,0x2D,0x2E,0x2F };

    Img = (UCHAR *)malloc(IMG_BYTES);
    Before = (UCHAR *)malloc(PAGE_BYTES);
    memset(Img, 0, IMG_BYTES);

    Status = InitCtx(&Ctx, 0);
    EXPECT(Status == STATUS_SUCCESS, "init for emit");

    memset(P, 0, sizeof(P));
    P[0].RedoOperation = NTFS_LFS_OP_UPDATE_NONRESIDENT_VALUE;
    P[0].UndoOperation = NTFS_LFS_OP_UPDATE_NONRESIDENT_VALUE;
    P[0].RedoData = Redo; P[0].RedoLength = sizeof(Redo);
    P[0].UndoData = Undo; P[0].UndoLength = sizeof(Undo);
    P[0].TransactionId = 0x1234;
    P[0].TargetVcn = 0x99;

    /* Emit the first record: it goes into the tail page, which only its
     * tail copy carries to the disk. */
    g_TailSlot = 0;
    Status = EmitInto(Img, &Ctx, P, 1, &Lsn1);
    EXPECT(Status == STATUS_SUCCESS, "first batch succeeds");
    EXPECT(Lsn1 != 0, "first record gets a non-zero LSN");
    EXPECT(NtfsLfsLsnToOffset(Ctx.SeqNumberBits, Lsn1) == FIRST_RCRD + 0x40, "first record at the first data slot");
    EXPECT(Ctx.LastLsn == Lsn1 && Ctx.OldestLsn == Lsn1, "context LastLsn/OldestLsn track the emit");
    EXPECT(Ctx.StagedPages == 0 && NtfsLfsTailHasRecords(&Ctx), "the record waits in the tail page");

    /* The first tail copy must parse (USA fixup stamped over the payload),
     * name the page it copies and its last record. */
    Status = ParseRcrdCopy(NULL, Img + 2 * PAGE_BYTES, &First);
    EXPECT(Status == STATUS_SUCCESS, "tail copy parses (USA valid)");
    EXPECT(First != NULL, "first-record pointer populated after emit");
    if (First != NULL)
    {
        PNTFS_LFS_PAGE_HEADER Hdr = (PNTFS_LFS_PAGE_HEADER)g_scratch;
        EXPECT(First->ThisLsn == Lsn1, "parsed record ThisLsn == emitted LSN");
        EXPECT(First->ClientPreviousLsn == 0, "first record of a new log has no predecessor");
        EXPECT(First->RedoOperation == NTFS_LFS_OP_UPDATE_NONRESIDENT_VALUE,
               "parsed RedoOperation matches");
        EXPECT(First->RedoLength == sizeof(Redo), "parsed redo length matches");
        EXPECT(First->UndoLength == sizeof(Undo), "parsed undo length matches");
        /* Redo/UndoOffset are relative to the client data (record + 0x30). */
        EXPECT(memcmp((PUCHAR)First + 0x30 + First->RedoOffset,
                      Redo, sizeof(Redo)) == 0,
               "redo payload survived USA fixup");
        EXPECT(memcmp((PUCHAR)First + 0x30 + First->UndoOffset,
                      Undo, sizeof(Undo)) == 0,
               "undo payload survived USA fixup");
        EXPECT(Hdr->Header.Lsn == FIRST_RCRD && Hdr->LastEndLsn == Lsn1 &&
               (Hdr->Flags & NTFS_LFS_PAGE_FLAG_RECORD_END), "tail copy names its page and its last record");
    }
    EXPECT(FixupCopy(Img + FIRST_RCRD, "RCRD") != STATUS_SUCCESS, "the tail page is not written in place");

    /* The restart area must now be DIRTY with CurrentLsn == the emit LSN. */
    Status = ParseRstrCopy(NULL, Img, &Primary, NULL);
    EXPECT(Status == STATUS_SUCCESS, "restart parses after emit");
    EXPECT((Primary.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) == 0,
           "emit flips the log to DIRTY");
    EXPECT(Primary.CurrentLsn == Lsn1, "restart CurrentLsn == emitted LSN");
    EXPECT(Primary.LastLsnDataLength != 0,
           "restart dirty landmark records a non-zero data length");

    /* A second batch of two records: packed right behind the first one, in
     * the same tail page; its copy goes to the other tail-copy page, and
     * the first copy, holding the acknowledged record, is left alone. */
    memcpy(Before, Img + 2 * PAGE_BYTES, PAGE_BYTES);
    P[1].RedoOperation = NTFS_LFS_OP_FORGET_TRANSACTION;
    P[1].TransactionId = 0x1234;
    Status = EmitInto(Img, &Ctx, P, 2, Pair);
    Lsn2 = Pair[1];
    EXPECT(Status == STATUS_SUCCESS, "second batch succeeds");
    EXPECT(Pair[0] > Lsn1 && Pair[1] > Pair[0], "LSNs advance within and across batches");
    EXPECT(NtfsLfsLsnToOffset(Ctx.SeqNumberBits, Pair[0]) ==
           FIRST_RCRD + 0x40 + NtfsLfsRecordLength(sizeof(Redo), sizeof(Undo), 0),
           "a batch is packed behind the record before it");
    EXPECT(memcmp(Before, Img + 2 * PAGE_BYTES, PAGE_BYTES) == 0, "the last tail copy is never overwritten next");
    Status = ParseRcrdCopy(NULL, Img + 3 * PAGE_BYTES, &First);
    EXPECT(Status == STATUS_SUCCESS && First != NULL && First->ThisLsn == Lsn1, "the new tail copy starts with the first record");
    if (First != NULL)
    {
        Second = (PNTFS_LFS_RECORD_HEADER)((PUCHAR)First + NtfsLfsRecordLength(sizeof(Redo), sizeof(Undo), 0));
        EXPECT(Second->ThisLsn == Pair[0] && Second->ClientPreviousLsn == Lsn1, "the second batch chains back to the first record");
        Second = (PNTFS_LFS_RECORD_HEADER)((PUCHAR)Second + NtfsLfsRecordLength(sizeof(Redo), sizeof(Undo), 0));
        EXPECT(Second->ThisLsn == Pair[1] && Second->ClientPreviousLsn == Pair[0] &&
               Second->RedoOperation == NTFS_LFS_OP_FORGET_TRANSACTION,
               "records of a batch follow each other");
        EXPECT(((PNTFS_LFS_PAGE_HEADER)g_scratch)->LastEndLsn == Lsn2, "the newer copy names the newer record");
    }
    Status = ParseRstrCopy(NULL, Img + PAGE_BYTES, &Backup, NULL);
    EXPECT(Status == STATUS_SUCCESS && Backup.CurrentLsn == Lsn2, "the other restart copy names the newest record");
    Status = ParseRstrCopy(NULL, Img, &Primary, NULL);
    EXPECT(Status == STATUS_SUCCESS && Primary.CurrentLsn == Lsn1, "the copies alternate");

    /* Records fill the tail page: it is staged, stamped, for its one write
     * in place, holding every record put on it; the next page is the tail. */
    {
        ULONGLONG More[40], Last = 0;
        ULONG k, Batches = 0;
        PNTFS_LFS_RECORD_HEADER R;

        while (Ctx.StagedPages == 0 && Batches < 64)
        {
            Status = EmitInto(Img, &Ctx, P, 1, &Last);
            Batches++;
            if (!NT_SUCCESS(Status))
                break;
        }
        EXPECT(NT_SUCCESS(Status) && Ctx.StagedPages == 1 && Ctx.StagedFirst == FIRST_RCRD &&
               Ctx.NextPage == FIRST_RCRD + PAGE_BYTES, "a full tail page is staged; the next page is the tail");
        Status = ParseRcrdCopy(NULL, Img + FIRST_RCRD, &R);
        EXPECT(Status == STATUS_SUCCESS && R != NULL && R->ThisLsn == Lsn1, "the full page holds the first record");
        for (k = 0; R != NULL && k < 3; k++)
            R = (PNTFS_LFS_RECORD_HEADER)((PUCHAR)R + ((0x30 + R->ClientDataLength + 7) & ~7));
        EXPECT(R != NULL && R->ThisLsn > Lsn2 && R->ClientPreviousLsn == Lsn2, "and the records after it, in order");
        (void)More;
    }

    /* Clean dismount: both restart copies CLEAN with CurrentLsn = last. */
    {
        ULONG Offset;
        int k;
        for (k = 0; k < 2; k++)
        {
            Status = NtfsLfsBuildNextRestart(&Ctx, TRUE, g_scratch, &Offset);
            EXPECT(Status == STATUS_SUCCESS, "clean restart builds");
            memcpy(Img + Offset, g_scratch, PAGE_BYTES);
        }
    }
    Status = ParseRstrCopy(NULL, Img, &Primary, NULL);
    EXPECT(Status == STATUS_SUCCESS, "restart parses after clean flush");
    Status = ParseRstrCopy(NULL, Img + PAGE_BYTES, &Backup, NULL);
    EXPECT(Status == STATUS_SUCCESS, "backup parses after clean flush");
    EXPECT((Primary.Flags & Backup.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) != 0,
           "clean flush restores the CLEAN flag on both copies");
    EXPECT(Primary.LastLsnDataLength == 0, "clean flush zeroes the dirty landmark");
    EXPECT(Primary.CurrentLsn == Ctx.LastLsn && Backup.CurrentLsn == Ctx.LastLsn, "clean restart CurrentLsn == last emit");

    free(Before);
    free(Img);
}

/* A record longer than a page continues after the next page's header. */
static void TestMultiPage(void)
{
    LFS_WRITE_CONTEXT Ctx;
    LFS_EMIT_PARAMS P;
    UCHAR *Img, *Joined;
    static UCHAR Redo[3000], Undo[3000];
    PNTFS_LFS_RECORD_HEADER Rec;
    PNTFS_LFS_PAGE_HEADER Hdr;
    ULONGLONG Lsn;
    ULONG Length, First, i;
    NTSTATUS Status;

    Img = calloc(1, IMG_BYTES);
    Joined = calloc(1, 2 * PAGE_BYTES);
    for (i = 0; i < sizeof(Redo); i++)
    {
        Redo[i] = (UCHAR)(i * 7);
        Undo[i] = (UCHAR)(i * 13 + 1);
    }
    EXPECT(InitCtx(&Ctx, 0) == STATUS_SUCCESS, "init for a multi-page record");
    g_TailSlot = 0;
    memset(&P, 0, sizeof(P));
    P.RedoOperation = P.UndoOperation = NTFS_LFS_OP_INITIALIZE_FILE_RECORD_SEGMENT;
    P.RedoData = Redo; P.RedoLength = sizeof(Redo);
    P.UndoData = Undo; P.UndoLength = sizeof(Undo);
    P.TransactionId = 9;
    Status = EmitInto(Img, &Ctx, &P, 1, &Lsn);
    EXPECT(Status == STATUS_SUCCESS && Ctx.StagedPages == 1, "a 6 KiB record fills the first page");

    Length = NtfsLfsRecordLength(sizeof(Redo), sizeof(Undo), 0);
    First = PAGE_BYTES - 0x40;
    EXPECT(ParseRcrdCopy(NULL, Img + FIRST_RCRD, &Rec) == STATUS_SUCCESS, "first page parses");
    Hdr = (PNTFS_LFS_PAGE_HEADER)g_scratch;
    EXPECT(Hdr->Header.Lsn == Lsn && !(Hdr->Flags & NTFS_LFS_PAGE_FLAG_RECORD_END),
           "first page: the record does not end here");
    memcpy(Joined, g_scratch + 0x40, First);
    EXPECT(((PNTFS_LFS_RECORD_HEADER)Joined)->Flags & NTFS_LFS_RECORD_FLAG_MULTI_PAGE, "MULTI_PAGE flag set");
    EXPECT(FixupCopy(Img + 2 * PAGE_BYTES, "RCRD") == STATUS_SUCCESS, "second page, the tail, parses from its copy");
    EXPECT(Hdr->Header.Lsn == FIRST_RCRD + PAGE_BYTES && Hdr->LastEndLsn == Lsn &&
           (Hdr->Flags & NTFS_LFS_PAGE_FLAG_RECORD_END) &&
           Hdr->NextRecordOffset == 0x40 + (Length - First), "second page: the record ends here");
    memcpy(Joined + First, g_scratch + 0x40, Length - First);
    Rec = (PNTFS_LFS_RECORD_HEADER)Joined;
    EXPECT(Rec->ThisLsn == Lsn, "reassembled record header");
    EXPECT(memcmp(Joined + 0x30 + Rec->RedoOffset, Redo, sizeof(Redo)) == 0 &&
           memcmp(Joined + 0x30 + Rec->UndoOffset, Undo, sizeof(Undo)) == 0,
           "redo and undo survive the page split");
    free(Joined);
    free(Img);
}

int main(void)
{
    TestSeqNumberBits();
    TestLsnRoundtrip();
    TestBuildRestartParses();
    TestInitContext();
    TestFormatRecord();
    TestEmitRoundtrip();
    TestMultiPage();

    if (g_failures == 0)
    {
        printf("PASS: NtfsLfs emission layer "
               "(Kreijstal/reactos#34 Phase 2 slice 1)\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_failures);
    return 1;
}
