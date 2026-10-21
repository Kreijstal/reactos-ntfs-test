/*
 * Crash consistency of the packed tail page and its two tail copies.
 *
 * The writer packs records into the tail page, the last page of $LogFile in
 * use, and never writes it in place until it is full: each force writes it
 * to one of the two tail-copy pages (log pages 2 and 3), in turn, before a
 * storage barrier.  A record is acknowledged once the barrier after the
 * write carrying it completes.  A crash may tear the write in progress, and
 * may lose any write issued since the last barrier.
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver, a
 * namespace workload runs with flushes; every storage write is watched.
 * Log pages written are parsed for the newest record they carry; at each
 * barrier, those become the durable LSN.  Crash images are taken at writes
 * of the tail-copy pages and of full record pages:
 *
 *   before    the crash comes just before the write;
 *   torn      the write lands only partly (its first 1..7 sectors), over
 *             the disk as it was before it;
 *   alone     the write lands whole, and every other write issued since
 *             the last barrier is lost.
 *
 * Every crash image must mount read-write after recovery, with a clean log,
 * recovery must have found every acknowledged record (the log it replayed
 * ends at or after the durable LSN), and the volume must check consistent.
 *
 * A writer that rewrote one tail-copy page, or the tail page in place, or
 * reused a tail copy's update sequence number, or a recovery that ignored
 * the tail copies or took the older one, fails this.
 */
#include <fcntl.h>
#include <unistd.h>

#include "hl_common.h"
#include "lfswrite.h"
#include "lfs_page.h"

static NTFS_FIXTURE Fix;
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); g_fail++; } } while (0)

#define MAX_POINTS 144
#define BEFORE     ((ULONG)-1)
#define LOG_PAGE   4096

static char Base[256];
static LONGLONG LogStart;       /* byte offset of $LogFile (contiguous here) */
static ULONG LogLength;
static ULONG Sector;

typedef struct _POINT
{
    char Path[300];
    ULONGLONG DurableLsn;
    const char *Kind;
    ULONG LogPage;
} POINT;

static POINT Points[MAX_POINTS];
static ULONG Taken, LogWrites, Every;
static ULONGLONG PendingLsn, DurableLsn;
static BOOLEAN Watching;

/* Writes issued since the last barrier, with what they overwrote. */
typedef struct _UNFLUSHED
{
    LONGLONG Offset;
    ULONG Length;
    PUCHAR Old;
} UNFLUSHED;
static UNFLUSHED Unflushed[4096];
static ULONG UnflushedCount;

static VOID
ForgetUnflushed(void)
{
    while (UnflushedCount != 0)
        free(Unflushed[--UnflushedCount].Old);
}

static BOOLEAN
CopyImage(const char *To)
{
    static UCHAR Buf[1 << 16], Zero[1 << 16];
    int Out = open(To, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    off_t At = 0;
    ssize_t n = -1;

    if (Out < 0)
        return FALSE;
    while ((n = pread(Fix.Fd, Buf, sizeof(Buf), At)) > 0)
    {
        if (memcmp(Buf, Zero, n) != 0 && pwrite(Out, Buf, n, At) != n)
            break;
        At += n;
    }
    if (n == 0 && ftruncate(Out, At) != 0)
        n = -1;
    close(Out);
    return n == 0;
}

static BOOLEAN
PatchImage(const char *Path, LONGLONG Offset, const UCHAR *Data, ULONG Length)
{
    int Fd = open(Path, O_WRONLY);
    BOOLEAN Ok;

    if (Fd < 0)
        return FALSE;
    Ok = pwrite(Fd, Data, Length, Offset) == (ssize_t)Length;
    close(Fd);
    return Ok;
}

/* The newest record a log page written at log offset Within carries. */
static ULONGLONG
PageLastLsn(ULONG Within, const UCHAR *Raw)
{
    static UCHAR Plain[LOG_PAGE];
    ULONGLONG Lsn = 0;

    if (Within < 2 * LOG_PAGE || !LfsUnfixPage(Raw, Plain, Sector))
        return 0;
    /* A tail copy names its page in Header.Lsn, its last record in
     * LastEndLsn; a page in place its last record in Header.Lsn. */
    memcpy(&Lsn, Plain + (Within < 4 * LOG_PAGE ? 0x20 : 0x08), 8);
    return Lsn;
}

static VOID
TakePoint(const char *Kind, ULONG Within, LONGLONG Offset, const UCHAR *Buffer, ULONG Length, ULONG Sectors)
{
    POINT *P = &Points[Taken];
    ULONG i;
    BOOLEAN Ok;

    snprintf(P->Path, sizeof(P->Path), "%s.p%02lu", Base, (unsigned long)Taken);
    P->Kind = Kind;
    P->LogPage = Within;
    P->DurableLsn = DurableLsn;
    Ok = CopyImage(P->Path);
    if (Sectors == BEFORE)
    {
        /* The disk as it is. */
    }
    else if (Ok && Sectors != 0)
    {
        /* Torn: its first sectors over the disk as it was. */
        Ok = PatchImage(P->Path, Offset, Buffer, Sectors * Sector);
    }
    else if (Ok)
    {
        /* Alone: every other write since the barrier is lost. */
        for (i = UnflushedCount; Ok && i-- != 0;)
            Ok = PatchImage(P->Path, Unflushed[i].Offset, Unflushed[i].Old, Unflushed[i].Length);
        if (Ok)
            Ok = PatchImage(P->Path, Offset, Buffer, Length);
    }
    if (Ok)
        Taken++;
}

static NTSTATUS
Hook(PVOID Context, LONGLONG Offset, ULONG Length, const UCHAR *Buffer, BOOLEAN Flush)
{
    ULONG Page, Within;
    ULONGLONG Lsn;

    (void)Context;
    if (!Watching)
        return STATUS_SUCCESS;
    if (Flush)
    {
        if (PendingLsn > DurableLsn)
            DurableLsn = PendingLsn;
        ForgetUnflushed();
        return STATUS_SUCCESS;
    }
    /* Log pages written: the records they carry become durable at the
     * next barrier.  Crash points at some of them. */
    if (Offset >= LogStart && Offset < LogStart + LogLength && ((Offset - LogStart) % LOG_PAGE) == 0)
    {
        for (Page = 0; Page < Length / LOG_PAGE; Page++)
        {
            Within = (ULONG)(Offset - LogStart) + Page * LOG_PAGE;
            if (Within < 2 * LOG_PAGE)
                continue;
            if (++LogWrites % Every == 0 && Taken + 3 <= MAX_POINTS)
            {
                const UCHAR *Data = Buffer + Page * LOG_PAGE;
                LONGLONG At = Offset + Page * LOG_PAGE;
                const char *Kind = Within < 4 * LOG_PAGE ? "tail copy" : "full page";

                TakePoint(Kind, Within, At, Data, LOG_PAGE, BEFORE);
                TakePoint(Kind, Within, At, Data, LOG_PAGE, 1 + (LogWrites / Every) % (LOG_PAGE / Sector - 1));
                TakePoint(Kind, Within, At, Data, LOG_PAGE, 0);
            }
            Lsn = PageLastLsn(Within, Buffer + Page * LOG_PAGE);
            if (Lsn > PendingLsn)
                PendingLsn = Lsn;
        }
    }
    if (UnflushedCount < sizeof(Unflushed) / sizeof(Unflushed[0]))
    {
        UNFLUSHED *U = &Unflushed[UnflushedCount];
        U->Old = malloc(Length);
        if (U->Old != NULL && pread(Fix.Fd, U->Old, Length, Offset) == (ssize_t)Length)
        {
            U->Offset = Offset;
            U->Length = Length;
            UnflushedCount++;
        }
        else
        {
            free(U->Old);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
FlushFile(const char *Name)
{
    WCHAR Path[300];
    PFILE_OBJECT F;
    NTSTATUS Status;

    HlPath(Path, "\\work", Name);
    Status = NtfsFixtureOpen(&Fix, Path, FILE_NON_DIRECTORY_FILE, &F);
    if (NT_SUCCESS(Status))
    {
        Status = NtfsFixtureFlush(&Fix, F);
        NtfsFixtureClose(&Fix, F);
    }
    return Status;
}

static NTSTATUS
Workload(void)
{
    char Name[64];
    ULONGLONG Mft;
    NTSTATUS Status;
    int i;

    Status = HlCreateDirectory(&Fix, "\\work");
    for (i = 0; NT_SUCCESS(Status) && i < 120; i++)
    {
        snprintf(Name, sizeof(Name), "tail-copy-%03d", i);
        Status = HlCreateFile(&Fix, "\\work", Name, &Mft, "x", 1);
        if (NT_SUCCESS(Status) && i % 7 == 0)
            Status = FlushFile(Name);
    }
    for (i = 1; NT_SUCCESS(Status) && i < 120; i += 3)
    {
        snprintf(Name, sizeof(Name), "tail-copy-%03d", i);
        Status = HlDeleteName(&Fix, "\\work", Name);
    }
    return Status;
}

static BOOLEAN
Start(void)
{
    PFILE_RECORD_HEADER Rec;
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    LONGLONG Lcn, Count;
    NTSTATUS Status;

    if (NtfsFixtureFormat(Base, 64ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Base, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
        return FALSE;
    Sector = Fix.Vcb->NtfsInfo.BytesPerSector;
    Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    Status = ReadFileRecord(Fix.Vcb, NTFS_FILE_LOGFILE, Rec);
    if (NT_SUCCESS(Status))
        Status = FindAttribute(Fix.Vcb, Rec, AttributeData, L"", 0, &Ctx, NULL);
    if (NT_SUCCESS(Status))
    {
        LogLength = (ULONG)AttributeDataLength(Ctx->pRecord);
        if (!FsRtlLookupLargeMcbEntry(&Ctx->DataRunsMCB, 0, &Lcn, &Count, NULL, NULL, NULL) ||
            Count * Fix.Vcb->NtfsInfo.BytesPerCluster < LogLength)
            Status = STATUS_NOT_SUPPORTED;
        LogStart = Lcn * Fix.Vcb->NtfsInfo.BytesPerCluster;
        ReleaseAttributeContext(Ctx);
    }
    free(Rec);
    return NT_SUCCESS(Status);
}

int
main(int argc, char **argv)
{
    NTSTATUS Status;
    ULONG i, Copies = 0, Full = 0;

    setbuf(stdout, NULL);
    snprintf(Base, sizeof(Base), "%s", argc > 1 ? argv[1] : "/tmp/test_logfile_tailcopy.img");

    /* First pass: how many log pages the workload writes. */
    if (!Start())
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume with a contiguous log\n");
        return 1;
    }
    Every = MAXULONG;
    Fix.IoHook = Hook;
    Watching = TRUE;
    Status = Workload();
    Watching = FALSE;
    Fix.IoHook = NULL;
    ForgetUnflushed();
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: workload 0x%x\n", (unsigned)Status);
        return 1;
    }
    printf("  the workload writes %lu log pages\n", (unsigned long)LogWrites);

    /* Second pass, on a new volume: crash images at log page writes. */
    Every = LogWrites / (MAX_POINTS / 3) + 1;
    LogWrites = 0;
    PendingLsn = DurableLsn = 0;
    if (!Start())
        return 1;
    Fix.IoHook = Hook;
    Watching = TRUE;
    Status = Workload();
    Watching = FALSE;
    Fix.IoHook = NULL;
    ForgetUnflushed();
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    CHECK(NT_SUCCESS(Status), "second workload 0x%x", (unsigned)Status);
    for (i = 0; i < Taken; i++)
        Points[i].LogPage < 4 * LOG_PAGE ? Copies++ : Full++;
    printf("  %lu crash images: %lu at tail-copy writes, %lu at full page writes\n",
           (unsigned long)Taken, (unsigned long)Copies, (unsigned long)Full);

    for (i = 0; i < Taken; i++)
    {
        POINT *P = &Points[i];
        BOOLEAN Writable, Dirty;
        char Label[64];

        snprintf(Label, sizeof(Label), "crash %lu (%s %s)", (unsigned long)i, P->Kind,
                 i % 3 == 0 ? "before" : i % 3 == 1 ? "torn" : "alone");
        Status = NtfsFixtureAttach(&Fix, P->Path, 0, 0, 512, FALSE, FALSE);
        if (NT_SUCCESS(Status))
            Status = NtfsFixtureMount(&Fix);
        CHECK(NT_SUCCESS(Status), "%s: mount 0x%x", Label, (unsigned)Status);
        if (!NT_SUCCESS(Status))
        {
            NtfsFixtureDetach(&Fix);
            continue;
        }
        Writable = !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY);
        Dirty = (Fix.Vcb->NtfsInfo.Flags & NTFS_VOLUME_FLAG_DIRTY) != 0;
        CHECK(Writable && !Fix.Vcb->LogFileDirty, "%s: mounted %s, log %s", Label,
              Writable ? "writable" : "read-only", Fix.Vcb->LogFileDirty ? "dirty" : "clean");
        /* LogFileLsn: the last record recovery found (or the clean
         * restart area's). */
        CHECK(Fix.Vcb->LogFileLsn >= P->DurableLsn, "%s: recovery ended at 0x%llx, before the acknowledged 0x%llx",
              Label, (unsigned long long)Fix.Vcb->LogFileLsn, (unsigned long long)P->DurableLsn);
        CHECK(!Dirty, "%s: marked for chkdsk", Label);
        NtfsFixtureDismount(&Fix);
        if (!Dirty)
            CHECK(NtfsFixtureCheck(&Fix, Label) == 0, "%s: replayed volume consistent", Label);
        NtfsFixtureDetach(&Fix);
        unlink(P->Path);
    }
    CHECK(Copies >= 16 && Full >= 8, "too few crash images (%lu tail copy, %lu full page)",
          (unsigned long)Copies, (unsigned long)Full);
    unlink(Base);
    if (g_fail)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: torn and reordered tail-copy and log page writes lose no acknowledged record\n");
    return 0;
}
