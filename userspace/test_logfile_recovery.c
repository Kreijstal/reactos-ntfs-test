/*
 * Regression test for $LogFile recovery/replay semantics.
 *
 * This goes beyond "journal state changed": it encodes a crash-and-replay
 * contract for a metadata transaction that must survive replay.
 *
 * On a volume formatted by ntfslib's NtfsFormat (4 KiB clusters, 1 KiB
 * records) and mounted by the driver (logging on by default), a named
 * stream is grown one run at a time (the free space is left in one-cluster
 * holes) until it migrates out of its base record behind an
 * $ATTRIBUTE_LIST.  The disk is copied at the instant the base record's
 * migrated image is about to be written (the storage write hook fires
 * before it lands):
 *
 *   committed    once the write request completed, its commit in the log,
 *                with the base record as it was at that instant: its write
 *                never reached the disk.  Recovery must replay the logged
 *                base record, so that
 *                  - the base record is in use, carries the $ATTRIBUTE_LIST
 *                    and no longer holds the stream;
 *                  - the extension record is in use and holds the stream,
 *                    and no list;
 *   uncommitted  that instant itself: the request's commit is not in the
 *                log.  Recovery rolls it back, as Windows does: the base
 *                record holds the stream and no list, the extension record
 *                is not in use, and the volume checks consistent.
 */
#include <fcntl.h>
#include <unistd.h>

#include "retr_common.h"
#include "hl_common.h"
#include "lfswrite.h"

#define HOLES     700
#define MAX_RUNS  1000

typedef struct _TEST_LOG_ENV
{
    const char *ImagePath;
    char CrashPath[512];
    char CommittedPath[512];
    UCHAR CrashBase[4096];
    ULONGLONG TargetMft;
    ULONGLONG ChildMft;
    LONGLONG BaseOffset;        /* the base record on the volume */
    BOOLEAN Armed;
    BOOLEAN Crashed;
} TEST_LOG_ENV;

static const WCHAR StreamName[] = L"recover";

/* Copies the volume as it is now: the disk after a crash at this instant.
 * All-zero blocks are left as holes of the (sparse) copy. */
static BOOLEAN
Snapshot(const char *Path)
{
    static UCHAR Buf[1 << 16], Zero[1 << 16];
    int Out = open(Path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    off_t At = 0;
    ssize_t n;

    if (Out < 0)
        return FALSE;
    while ((n = pread(Fix.Fd, Buf, sizeof(Buf), At)) > 0)
    {
        if (memcmp(Buf, Zero, n) != 0 && pwrite(Out, Buf, n, At) != n)
        {
            close(Out);
            return FALSE;
        }
        At += n;
    }
    if (n != 0 || ftruncate(Out, At) != 0)
    {
        close(Out);
        return FALSE;
    }
    close(Out);
    return TRUE;
}

/* Whether the record image about to be written carries an $ATTRIBUTE_LIST
 * (update sequence array undone on a copy). */
static BOOLEAN
ImageHasList(const UCHAR *Image)
{
    ULONG Size = Fix.Vcb->NtfsInfo.BytesPerFileRecord, Sector = Fix.Vcb->NtfsInfo.BytesPerSector, i;
    PUCHAR Rec = malloc(Size);
    PFILE_RECORD_HEADER H = (PVOID)Rec;
    PNTFS_ATTR_RECORD A;
    BOOLEAN Has = FALSE;

    memcpy(Rec, Image, Size);
    for (i = 1; i < H->Ntfs.UsaCount && i * Sector <= Size; i++)
        memcpy(Rec + i * Sector - 2, Rec + H->Ntfs.UsaOffset + 2 * i, 2);
    for (A = (PNTFS_ATTR_RECORD)(Rec + H->AttributeOffset);
         (PUCHAR)A + 8 <= Rec + Size && A->Type != AttributeEnd && A->Length != 0;
         A = (PNTFS_ATTR_RECORD)((PUCHAR)A + A->Length))
    {
        if (A->Type == AttributeAttributeList)
            Has = TRUE;
    }
    free(Rec);
    return Has;
}

/* Storage write hook: the first write of the base record in its migrated
 * form is the crash point; the disk is taken just before it lands. */
static NTSTATUS
CrashHook(PVOID Context, LONGLONG Offset, ULONG Length, const UCHAR *Buffer, BOOLEAN Flush)
{
    TEST_LOG_ENV *Env = Context;
    ULONG Size = Fix.Vcb->NtfsInfo.BytesPerFileRecord;

    if (!Env->Armed || Env->Crashed || Flush)
        return STATUS_SUCCESS;
    if (Offset <= Env->BaseOffset && Offset + (LONGLONG)Length >= Env->BaseOffset + (LONGLONG)Size &&
        ImageHasList(Buffer + (Env->BaseOffset - Offset)))
    {
        Env->Crashed = Snapshot(Env->CrashPath);
        /* The base record as it is on the disk now, before the write. */
        if (Env->Crashed)
            Env->Crashed = NT_SUCCESS(NtfsFixtureReadRaw(&Fix, Env->BaseOffset, Env->CrashBase, Size));
        if (!Env->Crashed)
            fprintf(stderr, "could not snapshot the crash image\n");
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
TestLogInitFixture(const char *ImagePath, TEST_LOG_ENV *Env)
{
    PFILE_OBJECT Fill;
    NTSTATUS Status;
    ULONG i, Chunk;
    WCHAR Path[32];

    Env->ImagePath = ImagePath;
    snprintf(Env->CrashPath, sizeof(Env->CrashPath), "%s.crash", ImagePath);
    snprintf(Env->CommittedPath, sizeof(Env->CommittedPath), "%s.committed", ImagePath);
    /* 1 GiB: an 8 MiB $LogFile (1/128 of the volume).  ntfs-port's writer
     * does not recycle the log, and every run the stream gains logs its
     * base record (and more). */
    if (NtfsFixtureFormat(ImagePath, 1ULL << 30, 512, 4096, NULL) != 0)
        return STATUS_UNSUCCESSFUL;
    Status = NtfsFixtureAttach(&Fix, ImagePath, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
        return Status;
    Cluster = Fix.Vcb->NtfsInfo.BytesPerCluster;

    /* One-cluster holes: small files, the rest of the volume allocated to
     * one file (its end of file moved, nothing written), every even small
     * file deleted. */
    for (i = 0; NT_SUCCESS(Status) && i < 2 * HOLES; i++)
    {
        PFILE_OBJECT F;
        char A[32];
        snprintf(A, sizeof(A), "\\small%04u", i);
        AsciiToW(Path, A);
        Status = NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
        if (NT_SUCCESS(Status))
        {
            Status = WriteTagged(F, 0xFD, 0, 1);
            NtfsFixtureClose(&Fix, F);
        }
    }
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreateFile(&Fix, L"\\fill", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &Fill);
    if (NT_SUCCESS(Status))
    {
        ULONGLONG Eof = 0;
        for (Chunk = 1U << 20; Chunk != 0; Chunk /= 2)
        {
            while (NT_SUCCESS(SetEof(Fill, (LONGLONG)(Eof + Chunk) * Cluster)))
                Eof += Chunk;
        }
        NtfsFixtureClose(&Fix, Fill);
    }
    for (i = 0; NT_SUCCESS(Status) && i < 2 * HOLES; i += 2)
    {
        FILE_DISPOSITION_INFORMATION Disp = { TRUE };
        PFILE_OBJECT D;
        char A[32];
        snprintf(A, sizeof(A), "\\small%04u", i);
        AsciiToW(Path, A);
        Status = NtfsFixtureOpen(&Fix, Path, FILE_NON_DIRECTORY_FILE, &D);
        if (NT_SUCCESS(Status))
        {
            Status = NtfsFixtureSetInformation(&Fix, D, FileDispositionInformation, &Disp, sizeof(Disp), NULL, FALSE);
            NtfsFixtureClose(&Fix, D);
        }
    }
    return Status;
}

/* The file \recover with its named stream "recover", one run so far. */
static NTSTATUS
TestLogCreateMigratableFile(TEST_LOG_ENV *Env, const WCHAR *Stream, ULONGLONG *MftIndexOut)
{
    PFILE_OBJECT F;
    NTSTATUS Status;
    ULONGLONG Byte, Count;
    LONGLONG Lcn;

    (void)Stream;
    Status = HlCreateFile(&Fix, "", "recover", MftIndexOut, NULL, 0);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreateFile(&Fix, L"\\recover:recover", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = WriteTagged(F, 0x5E, 0, 1);
    NtfsFixtureClose(&Fix, F);

    Byte = *MftIndexOut * Fix.Vcb->NtfsInfo.BytesPerFileRecord;
    if (!FsRtlLookupLargeMcbEntry(&Fix.Vcb->MFTContext->DataRunsMCB, Byte / Cluster, &Lcn,
                                  (PLONGLONG)&Count, NULL, NULL, NULL) || Lcn < 0)
        return STATUS_FILE_CORRUPT_ERROR;
    Env->BaseOffset = Lcn * Cluster + (LONGLONG)(Byte % Cluster);
    return Status;
}

/* Logging on; the stream grows a run at a time until its base record is
 * written in migrated form (the hook takes the crash image then), and the
 * mutation runs to its end on the live volume. */
static NTSTATUS
TestLogBeginMetadataMutation(TEST_LOG_ENV *Env, ULONGLONG TargetMft, ULONGLONG *ChildMftOut)
{
    PFILE_RECORD_HEADER Rec;
    PNTFS_ATTRIBUTE_LIST_ITEM List = NULL;
    ULONG Length = 0, Off;
    PFILE_OBJECT F;
    NTSTATUS Status;
    ULONG i;

    ExAcquireResourceExclusiveLite(&Fix.Vcb->IoResource, TRUE);
    ExAcquireResourceExclusiveLite(&Fix.Vcb->DirResource, TRUE);
    Status = NtfsLfsEnableWriter(Fix.Vcb->LfsWriter);
    ExReleaseResourceLite(&Fix.Vcb->DirResource);
    ExReleaseResourceLite(&Fix.Vcb->IoResource);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = NtfsFixtureCreate(&Fix, NULL, L"\\recover:recover", FILE_ALL_ACCESS, 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                               FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING |
                               FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    Fix.IoHook = CrashHook;
    Fix.IoHookContext = Env;
    Env->Armed = TRUE;
    for (i = 1; NT_SUCCESS(Status) && !Env->Crashed && i < MAX_RUNS; i++)
        Status = WriteTagged(F, 0x5E, i, 1);
    Env->Armed = FALSE;
    Fix.IoHook = NULL;
    NtfsFixtureClose(&Fix, F);
    /* The request has completed and committed; its base record write is
     * the one that never reached the disk. */
    if (Env->Crashed)
    {
        int Fd;
        Env->Crashed = Snapshot(Env->CommittedPath) && (Fd = open(Env->CommittedPath, O_WRONLY)) >= 0;
        if (Env->Crashed)
        {
            Env->Crashed = pwrite(Fd, Env->CrashBase, Fix.Vcb->NtfsInfo.BytesPerFileRecord, Env->BaseOffset) ==
                           (ssize_t)Fix.Vcb->NtfsInfo.BytesPerFileRecord;
            close(Fd);
        }
    }
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "stream write at VCN %u: 0x%x\n", i - 1, (unsigned)Status);
        return Status;
    }
    if (!Env->Crashed)
        return STATUS_UNSUCCESSFUL;

    /* The extension record the live volume put the stream in. */
    Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    Status = ReadFileRecord(Fix.Vcb, TargetMft, Rec);
    if (NT_SUCCESS(Status))
        Status = NtfsReadAttributeList(Fix.Vcb, Rec, &List, &Length);
    for (Off = 0; NT_SUCCESS(Status) && Off + FIELD_OFFSET(NTFS_ATTRIBUTE_LIST_ITEM, Instance) + sizeof(USHORT) <= Length;)
    {
        PNTFS_ATTRIBUTE_LIST_ITEM It = (PNTFS_ATTRIBUTE_LIST_ITEM)((PUCHAR)List + Off);
        if (It->Length == 0)
            break;
        if (It->Type == AttributeData && It->NameLength == 7 &&
            !memcmp((PUCHAR)It + It->NameOffset, StreamName, 14))
            *ChildMftOut = It->MFTIndex & NTFS_MFT_MASK;
        Off += It->Length;
    }
    if (List)
        ExFreePoolWithTag(List, TAG_NTFS);
    free(Rec);
    if (NT_SUCCESS(Status) && (*ChildMftOut == 0 || *ChildMftOut == TargetMft))
        Status = STATUS_UNSUCCESSFUL;
    return Status;
}

/* The live volume is put away; the crash image is what is left. */
static NTSTATUS
TestLogCrashAfterRedoBeforeCheckpoint(TEST_LOG_ENV *Env, const char *Image)
{
    NTSTATUS Status = STATUS_SUCCESS;

    (void)Env;
    if (Fix.Vcb != NULL)
        Status = NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    if (!NT_SUCCESS(Status))
        return Status;
    return NtfsFixtureAttach(&Fix, Image, 0, 0, 512, FALSE, FALSE);
}

/* Mounting the crashed volume is where recovery runs. */
static NTSTATUS
TestLogReplayJournal(TEST_LOG_ENV *Env)
{
    NTSTATUS Status;

    (void)Env;
    Status = NtfsFixtureMount(&Fix);
    if (NT_SUCCESS(Status))
        printf("crash image mounted %s, $LogFile %s\n",
               (Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY) ? "read-only" : "writable",
               Fix.Vcb->LogFileDirty ? "dirty" : "clean");
    return Status;
}

static NTSTATUS
TestLogReadFileRecordState(TEST_LOG_ENV *Env, ULONGLONG MftIndex, BOOLEAN *InUseOut,
                           BOOLEAN *HasAttributeListOut, BOOLEAN *HasMigratedAttrOut)
{
    PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_RECORD A;
    NTSTATUS Status;

    (void)Env;
    *InUseOut = *HasAttributeListOut = *HasMigratedAttrOut = FALSE;
    Status = ReadFileRecord(Fix.Vcb, MftIndex, Rec);
    if (NT_SUCCESS(Status))
    {
        *InUseOut = (Rec->Flags & FRH_IN_USE) != 0;
        for (A = (PNTFS_ATTR_RECORD)((PUCHAR)Rec + Rec->AttributeOffset);
             A->Type != AttributeEnd && A->Length != 0;
             A = (PNTFS_ATTR_RECORD)((PUCHAR)A + A->Length))
        {
            if (A->Type == AttributeAttributeList)
                *HasAttributeListOut = TRUE;
            if (A->Type == AttributeData && A->NameLength == 7 &&
                !memcmp((PUCHAR)A + A->NameOffset, StreamName, 14))
                *HasMigratedAttrOut = TRUE;
        }
    }
    free(Rec);
    return Status;
}

static TEST_LOG_ENV *g_Env;

static void
RemoveCrashImage(void)
{
    if (g_Env != NULL && g_Env->CrashPath[0] != 0)
        unlink(g_Env->CrashPath);
    if (g_Env != NULL && g_Env->CommittedPath[0] != 0)
        unlink(g_Env->CommittedPath);
}

static int
CheckReplayOutcome(TEST_LOG_ENV *Env)
{
    BOOLEAN BaseInUse = FALSE, BaseHasList = FALSE, BaseHasAttr = FALSE;
    BOOLEAN ChildInUse = FALSE, ChildHasList = FALSE, ChildHasAttr = FALSE;

    if (!NT_SUCCESS(TestLogReadFileRecordState(Env, Env->TargetMft,
                                               &BaseInUse, &BaseHasList, &BaseHasAttr)))
    {
        fprintf(stderr, "FAIL: could not inspect base record after replay\n");
        return 1;
    }
    if (!NT_SUCCESS(TestLogReadFileRecordState(Env, Env->ChildMft,
                                               &ChildInUse, &ChildHasList, &ChildHasAttr)))
    {
        fprintf(stderr, "FAIL: could not inspect child record after replay\n");
        return 1;
    }

    if (!BaseInUse || !BaseHasList || BaseHasAttr)
    {
        fprintf(stderr, "FAIL: replayed base record is inconsistent (inuse=%d list=%d attr=%d)\n",
                BaseInUse, BaseHasList, BaseHasAttr);
        return 1;
    }
    if (!ChildInUse || !ChildHasAttr || ChildHasList)
    {
        fprintf(stderr, "FAIL: replayed child record is inconsistent (inuse=%d list=%d attr=%d)\n",
                ChildInUse, ChildHasList, ChildHasAttr);
        return 1;
    }

    return 0;
}

static int
CheckRollbackOutcome(TEST_LOG_ENV *Env)
{
    BOOLEAN BaseInUse = FALSE, BaseHasList = FALSE, BaseHasAttr = FALSE;
    BOOLEAN ChildInUse = FALSE, ChildHasList = FALSE, ChildHasAttr = FALSE;
    NTSTATUS Status;

    if (!NT_SUCCESS(TestLogReadFileRecordState(Env, Env->TargetMft, &BaseInUse, &BaseHasList, &BaseHasAttr)))
    {
        fprintf(stderr, "FAIL: could not inspect base record after rollback\n");
        return 1;
    }
    Status = TestLogReadFileRecordState(Env, Env->ChildMft, &ChildInUse, &ChildHasList, &ChildHasAttr);
    if (!BaseInUse || BaseHasList || !BaseHasAttr)
    {
        fprintf(stderr, "FAIL: rolled back base record is inconsistent (inuse=%d list=%d attr=%d)\n",
                BaseInUse, BaseHasList, BaseHasAttr);
        return 1;
    }
    if (NT_SUCCESS(Status) && ChildInUse)
    {
        fprintf(stderr, "FAIL: the rolled back extension record is still in use\n");
        return 1;
    }
    if (NtfsFixtureDismount(&Fix) != STATUS_SUCCESS || NtfsFixtureCheck(&Fix, "after rollback") != 0)
    {
        fprintf(stderr, "FAIL: the rolled back volume is inconsistent\n");
        return 1;
    }
    return 0;
}

int
main(int argc, char **argv)
{
    TEST_LOG_ENV Env;
    const char *ImagePath;
    int rc = 1;

    setbuf(stdout, NULL);
    ImagePath = (argc > 1) ? argv[1] : "/tmp/test_logfile_recovery.img";
    memset(&Env, 0, sizeof(Env));

    atexit(RemoveCrashImage);
    g_Env = &Env;
    if (!NT_SUCCESS(TestLogInitFixture(ImagePath, &Env)))
    {
        fprintf(stderr, "FAIL: could not initialize $LogFile recovery fixture\n");
        return 1;
    }
    if (!NT_SUCCESS(TestLogCreateMigratableFile(&Env, StreamName, &Env.TargetMft)))
    {
        fprintf(stderr, "FAIL: could not create migratable metadata target\n");
        return 1;
    }
    if (!NT_SUCCESS(TestLogBeginMetadataMutation(&Env, Env.TargetMft, &Env.ChildMft)))
    {
        fprintf(stderr, "FAIL: could not begin logged metadata mutation\n");
        return 1;
    }
    if (!NT_SUCCESS(TestLogCrashAfterRedoBeforeCheckpoint(&Env, Env.CommittedPath)))
    {
        fprintf(stderr, "FAIL: could not simulate crash window between redo and checkpoint\n");
        return 1;
    }
    if (!NT_SUCCESS(TestLogReplayJournal(&Env)))
    {
        fprintf(stderr, "FAIL: $LogFile replay failed\n");
        return 1;
    }
    if (CheckReplayOutcome(&Env) != 0)
        goto Cleanup;

    if (!NT_SUCCESS(TestLogCrashAfterRedoBeforeCheckpoint(&Env, Env.CrashPath)) ||
        !NT_SUCCESS(TestLogReplayJournal(&Env)))
    {
        fprintf(stderr, "FAIL: could not mount the uncommitted crash image\n");
        return 1;
    }
    if (CheckRollbackOutcome(&Env) != 0)
    {
        NtfsFixtureDetach(&Fix);
        return 1;
    }
    NtfsFixtureDetach(&Fix);
    printf("PASS: $LogFile replay restored a committed metadata transaction and rolled back an uncommitted one\n");
    return 0;

Cleanup:
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    return rc;
}
