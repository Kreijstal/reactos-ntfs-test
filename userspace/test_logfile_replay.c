/*
 * $LogFile restart recovery: redo, undo, fail-safe, and replay across a
 * wrapped log.
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver
 * (logging is on by default), a named stream's resident data, 300 bytes,
 * is rewritten in one request (only the file record changes: no directory
 * entry duplicates a named stream's size).  Two disks are kept:
 *
 *   uncommitted  copied just before the file record write lands: the
 *                request's records are in the log, its commit is not;
 *   committed    copied once the request completed (its commit is in the
 *                log, the log still dirty), with the file record put back
 *                as it was before: the write never reached the disk.
 *
 * Copies of them are mounted:
 *
 *   redo         committed: the change is replayed;
 *   undo         uncommitted: the request is rolled back (the record's
 *                before image), as Windows does with an interrupted one;
 *   lost commit  committed, the record that commits the write gone (the log
 *                ends before it): the write is rolled back;
 *   corrupt      committed, a sector of the page holding the record the
 *                scan starts from damaged: nothing is
 *                guessed, the volume mounts read-only, untouched but for
 *                the dirty bit that schedules chkdsk;
 *   windows      committed, the client record naming an NTFS restart
 *                record, as Windows' logs do: read-only, not marked dirty
 *                (the volume may be a hibernated Windows installation);
 *   autochk      chkdsk /f of the committed disk before any mount refuses
 *                to repair over its unrecovered log; of the corrupt one,
 *                after the mount marked it dirty, repairs it and resets the
 *                log, keeping its last LSN;
 *   wrap         the same change made after the 1 MiB log of a small
 *                volume has wrapped, redone and undone.
 * Every replayed volume mounts read-write with a clean log, not marked
 * dirty, and checks consistent with ntfslib's checker.
 */
#include <fcntl.h>
#include <unistd.h>

#include "lfs_common.h"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); g_fail++; } } while (0)

static char Base[256], Crash[300], Committed[300], Work[300];
static LONGLONG RecordOffset;
static BOOLEAN Armed, Crashed;
static UCHAR Old[1] = { 'A' }, New[300], Grown[300] = { 'A' }, PreRecord[1024];
static ULONGLONG CommitLsn, ChangeLsn, StartLsn;

static BOOLEAN
CopyFile(const char *From, const char *To)
{
    static UCHAR Buf[1 << 16], Zero[1 << 16];
    int In = open(From, O_RDONLY), Out = open(To, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    off_t At = 0;
    ssize_t n = -1;

    if (In >= 0 && Out >= 0)
    {
        while ((n = pread(In, Buf, sizeof(Buf), At)) > 0)
        {
            if (memcmp(Buf, Zero, n) != 0 && pwrite(Out, Buf, n, At) != n)
                break;
            At += n;
        }
        if (n == 0 && ftruncate(Out, At) != 0)
            n = -1;
    }
    if (In >= 0) close(In);
    if (Out >= 0) close(Out);
    return n == 0;
}

/* The disk as it is now, the instant before the file record write. */
static NTSTATUS
CrashHook(PVOID Context, LONGLONG Offset, ULONG Length, const UCHAR *Buffer, BOOLEAN Flush)
{
    ULONG Size = 1024, i;

    (void)Context;
    if (Armed && !Crashed && !Flush && Offset <= RecordOffset && Offset + (LONGLONG)Length >= RecordOffset + Size)
    {
        /* The write of the record whose stream holds the new data. */
        const UCHAR *Rec = Buffer + (RecordOffset - Offset);
        for (i = 0; i + 16 <= Size && memcmp(Rec + i, "RRRRRRRRRRRRRRRR", 16) != 0; i++);
        if (i + 16 > Size)
            return STATUS_SUCCESS;
        /* The record that brings the change: its LSN is stamped on it. */
        memcpy(&ChangeLsn, Rec + 8, sizeof(ChangeLsn));
        Crashed = CopyFile(Base, Crash);
        if (!Crashed)
            fprintf(stderr, "could not copy the crash image\n");
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
SetData(const UCHAR *Data, ULONG Length)
{
    PFILE_OBJECT F;
    ULONG_PTR Done;
    NTSTATUS Status = NtfsFixtureOpen(&Fix, L"\\replay:s", FILE_NON_DIRECTORY_FILE, &F);

    if (NT_SUCCESS(Status))
    {
        Status = NtfsFixtureWrite(&Fix, F, 0, Data, Length, FALSE, &Done);
        NtfsFixtureClose(&Fix, F);
    }
    return Status;
}

/* \replay holds exactly Length bytes of Data. */
static BOOLEAN
HasData(const UCHAR *Data, ULONG Length)
{
    static UCHAR Buf[1024];
    PFILE_OBJECT F;
    ULONG_PTR Done = 0;
    NTSTATUS Status = NtfsFixtureCreate(&Fix, NULL, L"\\replay:s", FILE_READ_DATA | SYNCHRONIZE, 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);

    if (!NT_SUCCESS(Status))
    {
        printf("  open 0x%x\n", (unsigned)Status);
        return FALSE;
    }
    memset(Buf, 0, sizeof(Buf));
    Status = NtfsFixtureRead(&Fix, F, 0, Buf, sizeof(Buf), FALSE, &Done);
    NtfsFixtureClose(&Fix, F);
    if (!((NT_SUCCESS(Status) || Status == STATUS_END_OF_FILE) && Done == Length &&
          memcmp(Buf, Data, Length) == 0))
    {
        printf("  read 0x%x, %lu bytes: %.8s\n", (unsigned)Status, (unsigned long)Done, Buf);
        return FALSE;
    }
    return TRUE;
}

static int
VolumeDirtyBit(void)
{
    PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    int Bit = -1;

    if (NT_SUCCESS(ReadFileRecord(Fix.Vcb, NTFS_FILE_VOLUME, Rec)) &&
        NT_SUCCESS(FindAttribute(Fix.Vcb, Rec, AttributeVolumeInformation, L"", 0, &Ctx, NULL)))
    {
        PVOLINFO_ATTRIBUTE Info = (PVOID)((PUCHAR)Ctx->pRecord + Ctx->pRecord->Resident.ValueOffset);
        Bit = (Info->Flags & NTFS_VOLUME_FLAG_DIRTY) != 0;
        ReleaseAttributeContext(Ctx);
    }
    free(Rec);
    return Bit;
}

/* Undo/redo the update sequence array of a page of Sector-sized sectors. */
static BOOLEAN
Unfix(PUCHAR Page, ULONG Size)
{
    PNTFS_RECORD_HEADER Hdr = (PVOID)Page;
    ULONG i;

    for (i = 1; i < Hdr->UsaCount; i++)
    {
        PUCHAR Tail = Page + i * LogSectorBytes - 2;
        if (i * LogSectorBytes > Size || memcmp(Tail, Page + Hdr->UsaOffset, 2))
            return FALSE;
        memcpy(Tail, Page + Hdr->UsaOffset + 2 * i, 2);
    }
    return TRUE;
}

static void
Refix(PUCHAR Page)
{
    PNTFS_RECORD_HEADER Hdr = (PVOID)Page;
    ULONG i;

    for (i = 1; i < Hdr->UsaCount; i++)
    {
        PUCHAR Tail = Page + i * LogSectorBytes - 2;
        memcpy(Page + Hdr->UsaOffset + 2 * i, Tail, 2);
        memcpy(Tail, Page + Hdr->UsaOffset, 2);
    }
}

/* The newest restart copy's CurrentLsn, from the attached image. */
static ULONGLONG
NewestCurrentLsn(ULONG *SeqBits)
{
    static UCHAR Page[LOG_PAGE];
    ULONGLONG Best = 0, Lsn;
    ULONG Copy;

    for (Copy = 0; Copy < 2; Copy++)
    {
        if (NT_SUCCESS(LfsReadLog(Copy * LOG_PAGE, Page, LOG_PAGE)) && !memcmp(Page, "RSTR", 4) &&
            Unfix(Page, LOG_PAGE))
        {
            memcpy(&Lsn, Page + 0x40, 8);
            memcpy(SeqBits, Page + 0x50, 4);
            if (Lsn > Best)
                Best = Lsn;
        }
    }
    return Best;
}

/* Rewrites both restart copies: CurrentLsn and the client's restart LSN. */
static BOOLEAN
PatchRestart(ULONGLONG CurrentLsn, ULONGLONG ClientRestartLsn)
{
    static UCHAR Page[LOG_PAGE];
    ULONG Copy;

    for (Copy = 0; Copy < 2; Copy++)
    {
        if (!NT_SUCCESS(LfsReadLog(Copy * LOG_PAGE, Page, LOG_PAGE)) || memcmp(Page, "RSTR", 4) ||
            !Unfix(Page, LOG_PAGE))
            return FALSE;
        if (CurrentLsn != 0)
            memcpy(Page + 0x40, &CurrentLsn, 8);
        if (ClientRestartLsn != 0)
            memcpy(Page + 0x78, &ClientRestartLsn, 8);
        Refix(Page);
        if (!NT_SUCCESS(LfsWriteLog(LogBpc, Copy * LOG_PAGE, Page, LOG_PAGE)))
            return FALSE;
    }
    return TRUE;
}

static NTSTATUS
Attach(const char *Path)
{
    NTSTATUS Status = NtfsFixtureAttach(&Fix, Path, 0, 0, 512, FALSE, FALSE);
    return Status;
}

/* \replay grows from 'A' to 300 bytes; the crash image is taken just before
 * its file record write.  Updates first resident writes of other sizes to
 * wrap the log, all logged after a fresh mount. */
static BOOLEAN
MakeCrash(ULONGLONG VolumeSize, ULONG Updates)
{
    PFILE_OBJECT F;
    ULONGLONG Mft, Byte;
    LONGLONG Lcn, Count;
    NTSTATUS Status;
    ULONG i;
    UCHAR Fill[200];

    if (NtfsFixtureFormat(Base, VolumeSize, 512, 4096, NULL) != 0 || !NT_SUCCESS(Attach(Base)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)) || !NT_SUCCESS(LfsLocateLog()))
        return FALSE;
    Status = NtfsFixtureCreateFile(&Fix, L"\\replay", FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
        return FALSE;
    Mft = NtfsFixtureFcb(F)->MFTIndex;
    NtfsFixtureClose(&Fix, F);
    Status = NtfsFixtureCreateFile(&Fix, L"\\replay:s", FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
        return FALSE;
    NtfsFixtureClose(&Fix, F);
    if (!NT_SUCCESS(SetData(Old, sizeof(Old))))
        return FALSE;
    Byte = Mft * Fix.Vcb->NtfsInfo.BytesPerFileRecord;
    if (!FsRtlLookupLargeMcbEntry(&Fix.Vcb->MFTContext->DataRunsMCB, Byte / LogBpc, &Lcn, &Count,
                                  NULL, NULL, NULL) || Lcn < 0)
        return FALSE;
    RecordOffset = Lcn * LogBpc + (LONGLONG)(Byte % LogBpc);
    /* A new session: nothing but file records changes in it from here. */
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) || !NT_SUCCESS(NtfsFixtureMount(&Fix)))
        return FALSE;
    for (i = 0; i < Updates; i++)
    {
        memset(Fill, 'a' + i % 26, sizeof(Fill));
        if (!NT_SUCCESS(SetData(Fill, 100 + i % 100)))
            return FALSE;
    }
    /* The change rewrites 300 bytes in place: one file record update. */
    if (!NT_SUCCESS(SetData(Grown, sizeof(Grown))) ||
        !NT_SUCCESS(NtfsFixtureReadRaw(&Fix, RecordOffset, PreRecord, sizeof(PreRecord))))
        return FALSE;
    Fix.IoHook = CrashHook;
    Armed = TRUE;
    Status = SetData(New, sizeof(New));
    Armed = FALSE;
    Fix.IoHook = NULL;
    if (!NT_SUCCESS(Status) || !Crashed)
        return FALSE;
    /* Committed: the request has completed, its commit is in the log, but
     * the file record write never reached the disk.  A flush of the stream
     * makes the commit durable, as FlushFileBuffers does. */
    {
        PFILE_OBJECT S;
        if (NT_SUCCESS(NtfsFixtureOpen(&Fix, L"\\replay:s", FILE_NON_DIRECTORY_FILE, &S)))
        {
            NtfsFixtureFlush(&Fix, S);
            NtfsFixtureClose(&Fix, S);
        }
    }
    {
        int Fd;
        if (!CopyFile(Base, Committed) || (Fd = open(Committed, O_WRONLY)) < 0)
            return FALSE;
        if (pwrite(Fd, PreRecord, sizeof(PreRecord), RecordOffset) != sizeof(PreRecord))
        {
            close(Fd);
            return FALSE;
        }
        close(Fd);
    }
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    return TRUE;
}

/* Mounts a copy of the crash image, after Patch, and checks the outcome. */
static void
Scenario(const char *Name, const char *Image, BOOLEAN (*Patch)(void), BOOLEAN ExpectWritable,
         const UCHAR *Data, ULONG Length, int ExpectDirty)
{
    NTSTATUS Status;
    BOOLEAN Writable;

    if (!CopyFile(Image, Work) || !NT_SUCCESS(Attach(Work)))
    {
        CHECK(FALSE, "%s: crash image copy", Name);
        return;
    }
    if (Patch != NULL)
        CHECK(Patch(), "%s: preparing the image", Name);
    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status), "%s: mount 0x%x", Name, (unsigned)Status);
    if (!NT_SUCCESS(Status))
    {
        NtfsFixtureDetach(&Fix);
        return;
    }
    Writable = !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY);
    printf("  %s: mounted %s, $LogFile %s, dirty bit %d\n", Name, Writable ? "writable" : "read-only",
           Fix.Vcb->LogFileDirty ? "dirty" : "clean", VolumeDirtyBit());
    CHECK(Writable == ExpectWritable, "%s: writable %d, expected %d", Name, Writable, ExpectWritable);
    CHECK(Fix.Vcb->LogFileDirty == !ExpectWritable, "%s: log %s", Name, Fix.Vcb->LogFileDirty ? "dirty" : "clean");
    CHECK(HasData(Data, Length), "%s: \\replay holds the %lu bytes expected", Name, (unsigned long)Length);
    CHECK(VolumeDirtyBit() == ExpectDirty, "%s: dirty bit %d, expected %d", Name, VolumeDirtyBit(), ExpectDirty);
    NtfsFixtureDismount(&Fix);
    if (ExpectWritable)
    {
        /* A volume marked dirty is chkdsk's to look at. */
        if (!ExpectDirty)
            CHECK(NtfsFixtureCheck(&Fix, Name) == 0, "%s: volume consistent", Name);
        Status = NtfsFixtureMount(&Fix);
        CHECK(NT_SUCCESS(Status) && !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY) && HasData(Data, Length),
              "%s: remounts writable with the data", Name);
        if (NT_SUCCESS(Status))
            NtfsFixtureDismount(&Fix);
    }
    NtfsFixtureDetach(&Fix);
}


static ULONGLONG
ImageCurrentLsn(void)
{
    ULONG SeqBits;
    return NewestCurrentLsn(&SeqBits);
}

static VOID
WipeLsn(PUCHAR Page, PVOID Context)
{
    memset(Page + *(PULONG)Context % LOG_PAGE, 0, 8);
}

/* The commit never reached the disk: the log ends before it (its first
 * bytes are gone from every version of its page), and the restart area
 * names nothing past the change. */
static BOOLEAN
PatchUncommitted(void)
{
    ULONG SeqBits, Offset;

    NewestCurrentLsn(&SeqBits);
    Offset = NtfsLfsLsnToOffset(SeqBits, CommitLsn);
    if (LfsPatchPageVersions(Offset - Offset % LOG_PAGE, WipeLsn, &Offset) == 0)
        return FALSE;
    return ImageCurrentLsn() <= ChangeLsn || PatchRestart(ChangeLsn, 0);
}

/* A sector of the page holding the record recovery starts from is torn, in
 * every version of the page. */
static BOOLEAN
PatchCorrupt(void)
{
    ULONG SeqBits, Offset;

    NewestCurrentLsn(&SeqBits);
    Offset = NtfsLfsLsnToOffset(SeqBits, StartLsn);
    return LfsTearPageVersions(Offset - Offset % LOG_PAGE) != 0;
}

static BOOLEAN
PatchWindows(void)
{
    return PatchRestart(0, ChangeLsn);
}


/* What autochk meets.  chkdsk /f on a volume whose log was not recovered
 * (a mount recovers it) must not repair anything over it; on one the
 * driver could not recover, and so marked dirty, it repairs and resets the
 * log, keeping its last LSN, and the volume then mounts read-write. */
static void
AutochkScenarios(void)
{
    ULONGLONG Before, After;
    int Unrecovered = 0, Rc;
    NTSTATUS Status;

    /* Not mounted yet: refused, nothing written, then recovered at mount. */
    if (!CopyFile(Committed, Work) || !NT_SUCCESS(Attach(Work)))
    {
        CHECK(FALSE, "autochk: image copy");
        return;
    }
    Before = ImageCurrentLsn();
    Rc = NtfsFixtureRepair(&Fix, "unrecovered", &Unrecovered);
    CHECK(Rc == 1 && Unrecovered, "chkdsk /f repaired over an unrecovered log (exit %d, refused %d)",
          Rc, Unrecovered);
    CHECK(ImageCurrentLsn() == Before, "chkdsk /f changed the unrecovered log");
    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status) && !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY) && HasData(New, sizeof(New)),
          "the log chkdsk refused is recovered at mount");
    if (NT_SUCCESS(Status))
        NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);

    /* Unrecoverable: marked dirty at mount, repaired, log reset. */
    if (!CopyFile(Committed, Work) || !NT_SUCCESS(Attach(Work)) || !PatchCorrupt())
    {
        CHECK(FALSE, "autochk: corrupt image");
        return;
    }
    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status) && (Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY) && VolumeDirtyBit() == 1,
          "an unrecoverable log mounts read-only, marked dirty");
    if (NT_SUCCESS(Status))
        NtfsFixtureDismount(&Fix);
    Before = ImageCurrentLsn();
    Rc = NtfsFixtureRepair(&Fix, "unrecoverable", &Unrecovered);
    CHECK(Rc == 0 || Rc == 2, "chkdsk /f of a volume marked dirty: exit %d", Rc);
    CHECK(!Unrecovered, "chkdsk /f refused a volume marked dirty");
    After = ImageCurrentLsn();
    CHECK(After == Before && After != 0, "the reset log lost its last LSN (0x%llx, was 0x%llx)",
          (unsigned long long)After, (unsigned long long)Before);
    Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status) && !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY) && !Fix.Vcb->LogFileDirty &&
          VolumeDirtyBit() == 0 && HasData(Grown, sizeof(Grown)),
          "after chkdsk /f the volume mounts read-write, clean, as it was on disk");
    if (NT_SUCCESS(Status))
    {
        NtfsFixtureDismount(&Fix);
        CHECK(NtfsFixtureCheck(&Fix, "after chkdsk /f") == 0, "consistent after chkdsk /f");
    }
    NtfsFixtureDetach(&Fix);
}

/* The change's transaction's commit, walking the record pages; the start
 * of the scan from the restart area. */
static BOOLEAN
FindRecords(ULONG *SeqOut)
{
    NTFS_LFS_RECORD_HEADER Change, Rec;
    ULONG SeqBits, Steps;
    ULONGLONG Lsn;
    BOOLEAN Ok;

    /* The log is where MakeCrash found it; the image is not mounted. */
    if (!NT_SUCCESS(Attach(Committed)))
        return FALSE;
    NewestCurrentLsn(&SeqBits);
    {
        static UCHAR R[LOG_PAGE];
        ULONG Copy;
        ULONGLONG Lsn;
        StartLsn = 0;
        for (Copy = 0; Copy < 2; Copy++)
        {
            if (NT_SUCCESS(LfsReadLog(Copy * LOG_PAGE, R, LOG_PAGE)) && !memcmp(R, "RSTR", 4) && Unfix(R, LOG_PAGE))
            {
                memcpy(&Lsn, R + 0x40, 8);
                if (Lsn >= ImageCurrentLsn())
                    memcpy(&StartLsn, R + 0x70, 8);
            }
        }
    }
    /* Walk the records from the start of the scan, as recovery does. */
    Ok = LfsReadRecordHeader(SeqBits, ChangeLsn, &Change) && Change.TransactionId != 0 &&
         (Change.RedoOperation == NTFS_LFS_OP_INITIALIZE_FILE_RECORD_SEGMENT ||
          Change.RedoOperation == NTFS_LFS_OP_UPDATE_NONRESIDENT_VALUE);
    CommitLsn = 0;
    for (Lsn = StartLsn, Steps = 0; Ok && CommitLsn == 0 && Steps < 100000 &&
                                    LfsReadRecordHeader(SeqBits, Lsn, &Rec); Steps++)
    {
        if (Rec.ThisLsn > ChangeLsn && Rec.RedoOperation == NTFS_LFS_OP_FORGET_TRANSACTION &&
            Rec.TransactionId == Change.TransactionId)
            CommitLsn = Rec.ThisLsn;
        Lsn = LfsNextRecordLsn(SeqBits, &Rec);
    }
    if (!Ok || CommitLsn == 0 || StartLsn == 0)
        printf("  log walk: change 0x%llx (op %u), start 0x%llx, commit 0x%llx, %lu records\n",
               (unsigned long long)ChangeLsn, (unsigned)Change.RedoOperation, (unsigned long long)StartLsn,
               (unsigned long long)CommitLsn, (unsigned long)Steps);
    Ok = Ok && CommitLsn != 0 && StartLsn != 0;
    *SeqOut = (ULONG)(ChangeLsn >> (64 - SeqBits));
    NtfsFixtureDetach(&Fix);
    return Ok;
}

int
main(int argc, char **argv)
{
    ULONG Seq = 0;

    setbuf(stdout, NULL);
    snprintf(Base, sizeof(Base), "%s", argc > 1 ? argv[1] : "/tmp/test_logfile_replay.img");
    snprintf(Crash, sizeof(Crash), "%s.crash", Base);
    snprintf(Committed, sizeof(Committed), "%s.committed", Base);
    snprintf(Work, sizeof(Work), "%s.work", Base);
    memset(New, 'R', sizeof(New));

    if (!MakeCrash(64ULL << 20, 0) || !FindRecords(&Seq))
    {
        fprintf(stderr, "FAIL: could not take the crash image\n");
        return 1;
    }
    Scenario("redo", Committed, NULL, TRUE, New, sizeof(New), 0);
    Scenario("undo", Crash, NULL, TRUE, Grown, sizeof(Grown), 0);
    Scenario("lost commit", Committed, PatchUncommitted, TRUE, Grown, sizeof(Grown), 0);
    Scenario("corrupt", Committed, PatchCorrupt, FALSE, Grown, sizeof(Grown), 1);
    Scenario("windows", Committed, PatchWindows, FALSE, Grown, sizeof(Grown), 0);
    AutochkScenarios();

    /* A 16 MiB volume: a 1 MiB log, which 400 logged updates
     * wrap several times. */
    Crashed = FALSE;
    if (!MakeCrash(16ULL << 20, 400) || !FindRecords(&Seq))
    {
        fprintf(stderr, "FAIL: could not take the wrapped crash image\n");
        return 1;
    }
    printf("  wrapped log: the change is in sequence %lu\n", (unsigned long)Seq);
    CHECK(Seq > 2, "the log wrapped before the change (sequence %lu)", (unsigned long)Seq);
    Scenario("wrap redo", Committed, NULL, TRUE, New, sizeof(New), 0);
    Scenario("wrap undo", Crash, NULL, TRUE, Grown, sizeof(Grown), 0);

    unlink(Crash);
    unlink(Committed);
    unlink(Work);
    unlink(Base);
    if (g_fail)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: $LogFile restart recovery (redo, undo, fail-safe, wrapped log)\n");
    return 0;
}
