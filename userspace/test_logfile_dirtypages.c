/*
 * Crash consistency of checkpoints that write only the dirty pages the log
 * needs to advance past.
 *
 * The volume stream's cache is write-back here (ntfs_fixture WriteBack): up
 * to a few dozen metadata pages stay dirty in memory, a lazy writer writes
 * the oldest ones (the log first), and only flushes of the stream write the
 * others.  The driver keeps a dirty page table of the pages logged writes
 * changed, each with the oldest record of a change not known to be on
 * disk; when the log is full a checkpoint writes the pages whose changes
 * keep the older half of it in use, and the restart area then names the
 * oldest record still needed.  A page left dirty must keep its records in
 * the log: a crash loses it, and recovery must redo it from them.
 *
 * On a small volume (a 1 MiB log) formatted by ntfslib's NtfsFormat and
 * mounted by the driver, a namespace workload that wraps the log several
 * times runs; every storage write and barrier is watched.  Crash images are
 * the disk just before every few writes: dirty pages in the cache are lost.
 * Every image must mount read-write after recovery with a clean log, not
 * marked for chkdsk, with every acknowledged record found, and check
 * consistent with ntfslib's checker.
 *
 * A checkpoint that dropped pages from the table without writing them, or
 * named an oldest record past a dirty page's, fails this.
 */
#include <fcntl.h>
#include <unistd.h>

#include "hl_common.h"
#include "lfswrite.h"
#include "lfs_page.h"

static NTFS_FIXTURE Fix;
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); g_fail++; } } while (0)

#define MAX_POINTS 80
#define LOG_PAGE   4096

static char Base[256];
static LONGLONG LogStart;
static ULONG LogLength, Sector;

typedef struct _POINT
{
    char Path[300];
    ULONGLONG DurableLsn;
} POINT;

static POINT Points[MAX_POINTS];
static ULONG Taken, Writes, Every, RestartWrites, WriteBackPages;
static ULONGLONG PendingLsn, DurableLsn;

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

static NTSTATUS
Hook(PVOID Context, LONGLONG Offset, ULONG Length, const UCHAR *Buffer, BOOLEAN Flush)
{
    static UCHAR Plain[LOG_PAGE];
    ULONG Page, Within;
    ULONGLONG Lsn;

    (void)Context;
    if (Flush)
    {
        if (PendingLsn > DurableLsn)
            DurableLsn = PendingLsn;
        return STATUS_SUCCESS;
    }
    if (++Writes % Every == 0 && Taken < MAX_POINTS)
    {
        snprintf(Points[Taken].Path, sizeof(Points[Taken].Path), "%s.p%02lu", Base, (unsigned long)Taken);
        Points[Taken].DurableLsn = DurableLsn;
        if (CopyImage(Points[Taken].Path))
            Taken++;
    }
    if (Offset >= LogStart && Offset < LogStart + LogLength && ((Offset - LogStart) % LOG_PAGE) == 0)
    {
        for (Page = 0; Page < Length / LOG_PAGE; Page++)
        {
            Within = (ULONG)(Offset - LogStart) + Page * LOG_PAGE;
            if (Within < 2 * LOG_PAGE)
            {
                RestartWrites++;
                continue;
            }
            if (!LfsUnfixPage(Buffer + Page * LOG_PAGE, Plain, Sector))
                continue;
            memcpy(&Lsn, Plain + (Within < 4 * LOG_PAGE ? 0x20 : 0x08), 8);
            if (Lsn > PendingLsn)
                PendingLsn = Lsn;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
Grow(const char *Name, ULONG Length)
{
    static UCHAR Data[6000];
    WCHAR Path[300];
    PFILE_OBJECT F;
    ULONG_PTR Done;
    NTSTATUS Status;

    memset(Data, Name[strlen(Name) - 1], sizeof(Data));
    HlPath(Path, "\\work", Name);
    Status = NtfsFixtureOpen(&Fix, Path, FILE_NON_DIRECTORY_FILE, &F);
    if (NT_SUCCESS(Status))
    {
        Status = NtfsFixtureWrite(&Fix, F, 0, Data, Length, FALSE, &Done);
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
    int i, Round;

    Status = HlCreateDirectory(&Fix, "\\work");
    for (Round = 0; NT_SUCCESS(Status) && Round < 12; Round++)
    {
        for (i = 0; NT_SUCCESS(Status) && i < 300; i++)
        {
            snprintf(Name, sizeof(Name), "dirty-page-table-%d-%03d", Round, i);
            Status = HlCreateFile(&Fix, "\\work", Name, &Mft, "x", 1);
            if (NT_SUCCESS(Status) && i % 5 == 0)
                Status = Grow(Name, 1500 + 10 * i);
        }
        for (i = Round & 1; NT_SUCCESS(Status) && i < 300; i += 2)
        {
            snprintf(Name, sizeof(Name), "dirty-page-table-%d-%03d", Round, i);
            Status = HlDeleteName(&Fix, "\\work", Name);
        }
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

    if (NtfsFixtureFormat(Base, 16ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Base, 0, 0, 512, FALSE, FALSE)))
        return FALSE;
    Fix.WriteBack = TRUE;
    Fix.WriteBackPages = WriteBackPages;
    if (!NT_SUCCESS(NtfsFixtureMount(&Fix)))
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

static NTSTATUS
Run(void)
{
    NTSTATUS Status;

    Fix.IoHook = Hook;
    Status = Workload();
    Fix.IoHook = NULL;
    printf("  lazy writer wrote %llu pages, flushes %llu, restart area written %lu times\n",
           (unsigned long long)Fix.LazyWrites, (unsigned long long)Fix.FlushWrites, (unsigned long)RestartWrites);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureDismount(&Fix);
    return Status;
}

/* One cache setting: the workload once to count its writes, then on a new
 * volume with crash images, each replayed and checked. */
static VOID
Variant(const char *Name, ULONG DirtyPages)
{
    NTSTATUS Status;
    ULONG i, Restarts;

    printf(" %s: up to %lu dirty pages\n", Name, (unsigned long)DirtyPages);
    WriteBackPages = DirtyPages;
    Every = MAXULONG;
    Taken = Writes = RestartWrites = 0;
    PendingLsn = DurableLsn = 0;
    if (!Start())
    {
        CHECK(FALSE, "%s: could not mount a formatted volume with a contiguous log", Name);
        return;
    }
    Status = Run();
    CHECK(NT_SUCCESS(Status), "%s: workload 0x%x", Name, (unsigned)Status);
    CHECK(NT_SUCCESS(Status) && NtfsFixtureCheck(&Fix, Name) == 0, "%s: volume consistent after the workload", Name);
    NtfsFixtureDetach(&Fix);
    Restarts = RestartWrites;
    printf("  the workload takes %lu writes\n", (unsigned long)Writes);
    /* The log wraps: checkpoints run while pages are dirty. */
    CHECK(Restarts >= 12, "%s: only %lu restart writes", Name, (unsigned long)Restarts);

    Every = Writes / MAX_POINTS + 1;
    Writes = RestartWrites = 0;
    PendingLsn = DurableLsn = 0;
    if (!Start())
        return;
    Status = Run();
    NtfsFixtureDetach(&Fix);
    CHECK(NT_SUCCESS(Status), "%s: second workload 0x%x", Name, (unsigned)Status);
    printf("  %lu crash images, one every %lu writes\n", (unsigned long)Taken, (unsigned long)Every);

    for (i = 0; i < Taken; i++)
    {
        BOOLEAN Writable, Dirty;
        char Label[64];

        snprintf(Label, sizeof(Label), "%s crash %lu", Name, (unsigned long)i);
        Status = NtfsFixtureAttach(&Fix, Points[i].Path, 0, 0, 512, FALSE, FALSE);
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
        CHECK(Fix.Vcb->LogFileLsn >= Points[i].DurableLsn, "%s: recovery ended at 0x%llx, before the acknowledged 0x%llx",
              Label, (unsigned long long)Fix.Vcb->LogFileLsn, (unsigned long long)Points[i].DurableLsn);
        CHECK(!Dirty, "%s: marked for chkdsk", Label);
        NtfsFixtureDismount(&Fix);
        if (!Dirty)
            CHECK(NtfsFixtureCheck(&Fix, Label) == 0, "%s: replayed volume consistent", Label);
        NtfsFixtureDetach(&Fix);
        unlink(Points[i].Path);
    }
    CHECK(Taken >= MAX_POINTS / 2, "%s: only %lu crash images", Name, (unsigned long)Taken);
}

int
main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    snprintf(Base, sizeof(Base), "%s", argc > 1 ? argv[1] : "/tmp/test_logfile_dirtypages.img");

    /* A lazy writer keeping a few dozen pages dirty, and none at all: only
     * checkpoints (and the dismount) write the pages. */
    Variant("lazy writer", 48);
    Variant("no lazy writer", 1u << 30);
    unlink(Base);
    if (g_fail)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: checkpoints that write only what the log needs keep every crash image recoverable\n");
    return 0;
}
