/*
 * Crash consistency through $LogFile replay, at many crash points.
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver
 * (logging on by default), a namespace workload runs: a directory gets
 * enough files to need index buffers, the files grow non-resident, get
 * renamed and partly deleted, subdirectories get files that are deleted.
 * Every few storage writes the disk is copied as it is at that instant,
 * before that write lands: a crash there.
 *
 * Every crash image must mount read-write after recovery, with a clean
 * $LogFile, and, unless recovery marked it for chkdsk, check consistent
 * with ntfslib's checker: replaying the log restores every metadata
 * structure the workload touched, not only file records.
 */
#include <fcntl.h>
#include <unistd.h>

#include "hl_common.h"
#include "lfswrite.h"

static NTFS_FIXTURE Fix;
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); g_fail++; } } while (0)

#define MAX_POINTS 64

static char Base[256], Points[MAX_POINTS][300];
static ULONG Writes, Every, Taken;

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
CrashHook(PVOID Context, LONGLONG Offset, ULONG Length, const UCHAR *Buffer, BOOLEAN Flush)
{
    (void)Context; (void)Offset; (void)Length; (void)Buffer;
    if (Flush)
        return STATUS_SUCCESS;
    if (++Writes % Every == 0 && Taken < MAX_POINTS)
    {
        snprintf(Points[Taken], sizeof(Points[Taken]), "%s.p%02lu", Base, (unsigned long)Taken);
        if (CopyImage(Points[Taken]))
            Taken++;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
Grow(const char *Name, ULONG Length)
{
    static UCHAR Data[20000];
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
Rename(const char *From, const char *To)
{
    UCHAR Buf[sizeof(FILE_RENAME_INFORMATION) + 600];
    PFILE_RENAME_INFORMATION Info = (PVOID)Buf;
    WCHAR Path[300], Target[300];
    PFILE_OBJECT F;
    NTSTATUS Status;

    HlPath(Path, "\\work", From);
    HlPath(Target, "\\work", To);
    memset(Buf, 0, sizeof(Buf));
    Info->FileNameLength = (ULONG)(wcslen(Target) * sizeof(WCHAR));
    memcpy(Info->FileName, Target, Info->FileNameLength);
    Status = NtfsFixtureOpen(&Fix, Path, 0, &F);
    if (NT_SUCCESS(Status))
    {
        Status = NtfsFixtureSetInformation(&Fix, F, FileRenameInformation, Info, sizeof(Buf), NULL, FALSE);
        NtfsFixtureClose(&Fix, F);
    }
    return Status;
}

static NTSTATUS
Workload(void)
{
    char Name[64], To[64], Dir[64];
    ULONGLONG Mft;
    NTSTATUS Status;
    int i;

    Status = HlCreateDirectory(&Fix, "\\work");
    for (i = 0; NT_SUCCESS(Status) && i < 60; i++)
    {
        snprintf(Name, sizeof(Name), "file-with-a-longer-name-%03d", i);
        Status = HlCreateFile(&Fix, "\\work", Name, &Mft, "x", 1);
    }
    for (i = 0; NT_SUCCESS(Status) && i < 60; i += 3)
    {
        snprintf(Name, sizeof(Name), "file-with-a-longer-name-%03d", i);
        Status = Grow(Name, 3000 + 300 * i);
    }
    for (i = 0; NT_SUCCESS(Status) && i < 60; i += 4)
    {
        snprintf(Name, sizeof(Name), "file-with-a-longer-name-%03d", i);
        snprintf(To, sizeof(To), "renamed-%03d", i);
        Status = Rename(Name, To);
    }
    for (i = 1; NT_SUCCESS(Status) && i < 60; i += 2)
    {
        snprintf(Name, sizeof(Name), "file-with-a-longer-name-%03d", i);
        Status = HlDeleteName(&Fix, "\\work", Name);
    }
    for (i = 0; NT_SUCCESS(Status) && i < 8; i++)
    {
        snprintf(Dir, sizeof(Dir), "\\work\\sub%d", i);
        Status = HlCreateDirectory(&Fix, Dir);
        if (NT_SUCCESS(Status))
            Status = HlCreateFile(&Fix, Dir, "inner", &Mft, "y", 1);
    }
    for (i = 0; NT_SUCCESS(Status) && i < 8; i += 2)
    {
        snprintf(Dir, sizeof(Dir), "\\work\\sub%d", i);
        /* (The harness cannot delete a directory: no FsRtl notify.) */
        Status = HlDeleteName(&Fix, Dir, "inner");
    }
    return Status;
}

int
main(int argc, char **argv)
{
    NTSTATUS Status;
    ULONG i, Clean = 0, Checked = 0;

    setbuf(stdout, NULL);
    snprintf(Base, sizeof(Base), "%s", argc > 1 ? argv[1] : "/tmp/test_logfile_crashpoints.img");

    /* First pass: how many writes the workload takes. */
    if (NtfsFixtureFormat(Base, 64ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Base, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }
    Every = MAXULONG;
    Fix.IoHook = CrashHook;
    Status = Workload();
    Fix.IoHook = NULL;
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: workload 0x%x\n", (unsigned)Status);
        return 1;
    }
    printf("  the workload takes %lu writes\n", (unsigned long)Writes);

    /* Second pass, on a new volume: a crash image every few writes. */
    Every = Writes / MAX_POINTS + 1;
    Writes = 0;
    if (NtfsFixtureFormat(Base, 64ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Base, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
        return 1;
    Fix.IoHook = CrashHook;
    Status = Workload();
    Fix.IoHook = NULL;
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    CHECK(NT_SUCCESS(Status), "second workload 0x%x", (unsigned)Status);
    printf("  %lu crash images, one every %lu writes\n", (unsigned long)Taken, (unsigned long)Every);

    for (i = 0; i < Taken; i++)
    {
        BOOLEAN Writable, Dirty;

        Status = NtfsFixtureAttach(&Fix, Points[i], 0, 0, 512, FALSE, FALSE);
        if (NT_SUCCESS(Status))
            Status = NtfsFixtureMount(&Fix);
        CHECK(NT_SUCCESS(Status), "crash %lu: mount 0x%x", (unsigned long)i, (unsigned)Status);
        if (!NT_SUCCESS(Status))
        {
            NtfsFixtureDetach(&Fix);
            continue;
        }
        Writable = !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY);
        Dirty = (Fix.Vcb->NtfsInfo.Flags & NTFS_VOLUME_FLAG_DIRTY) != 0;
        CHECK(Writable && !Fix.Vcb->LogFileDirty, "crash %lu: mounted %s, log %s", (unsigned long)i,
              Writable ? "writable" : "read-only", Fix.Vcb->LogFileDirty ? "dirty" : "clean");
        NtfsFixtureDismount(&Fix);
        if (!Dirty)
        {
            char Label[32];
            snprintf(Label, sizeof(Label), "crash %lu", (unsigned long)i);
            CHECK(NtfsFixtureCheck(&Fix, Label) == 0, "crash %lu: replayed volume consistent", (unsigned long)i);
            Clean++;
        }
        Checked++;
        NtfsFixtureDetach(&Fix);
        unlink(Points[i]);
    }
    printf("  %lu crash images replayed, %lu without a chkdsk mark\n", (unsigned long)Checked, (unsigned long)Clean);
    CHECK(Taken >= MAX_POINTS / 2, "only %lu crash images", (unsigned long)Taken);
    CHECK(Clean == Checked, "%lu replayed volumes were marked for chkdsk", (unsigned long)(Checked - Clean));
    unlink(Base);
    if (g_fail)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: every crash image replays to a consistent volume\n");
    return 0;
}
