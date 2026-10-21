/*
 * Write-ahead logging of $LogFile, wired into a mounted volume.
 *
 * ntfs-port logs metadata by default, as Windows does: a read-write mount
 * enables the volume's writer (Vcb->LfsWriter).  On a volume formatted by
 * ntfslib's NtfsFormat and mounted by the driver, with every storage write
 * and flush recorded:
 *
 *   1. The default: the writer is on after the mount, the restart area is
 *      still clean (nothing logged yet), the $Volume dirty bit is clear,
 *      and enabling it again changes nothing.
 *   2. Logging never sets the $Volume dirty bit (it means "chkdsk due").
 *   3. WAL ordering: for a metadata change, the log page holding its record
 *      and the restart pages reach the storage, and a flush completes,
 *      BEFORE the file record carrying that LSN is written.
 *   4. Page-LSN stamping: the LSN stamped on the record is non-zero, grows
 *      with every change, and names a log record on disk once the file
 *      record is written.
 *   5. The write cursor rolls onto later RCRD pages as records accumulate.
 *   6. Dismount: both restart pages go CLEAN with CurrentLsn = the last
 *      record and the dirty bit stays clear; the volume then mounts writable
 *      and consistent for ntfslib's checker.
 */
#include "lfs_common.h"

static int g_failures;
#define EXPECT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        g_failures++; \
    } \
} while (0)

/* ---- storage op log ------------------------------------------------- */

typedef struct { LONGLONG Offset; ULONG Length; BOOLEAN Flush; } OP;
static OP Ops[100000];
static ULONG NOps;

static NTSTATUS
Record(PVOID Context, LONGLONG Offset, ULONG Length, const UCHAR *Buffer, BOOLEAN Flush)
{
    (void)Context; (void)Buffer;
    if (NOps < sizeof(Ops) / sizeof(Ops[0]))
    {
        Ops[NOps].Offset = Offset;
        Ops[NOps].Length = Length;
        Ops[NOps].Flush = Flush;
        NOps++;
    }
    return STATUS_SUCCESS;
}

static BOOLEAN
IsLogWrite(const OP *Op)
{
    LONGLONG Start = LogLcn * Fix.Vcb->NtfsInfo.BytesPerCluster;
    return !Op->Flush && Op->Offset < Start + (LONGLONG)LogContig && Op->Offset + Op->Length > Start;
}

/* Index of the first write to the bytes of file record MftIndex at or after
 * From, -1 if none. */
static LONG
FirstRecordWrite(ULONGLONG MftIndex, ULONG From)
{
    ULONGLONG Byte = MftIndex * Fix.Vcb->NtfsInfo.BytesPerFileRecord;
    LONGLONG Lcn, Count, At;
    ULONG i;

    if (!FsRtlLookupLargeMcbEntry(&Fix.Vcb->MFTContext->DataRunsMCB, Byte / Fix.Vcb->NtfsInfo.BytesPerCluster,
                                  &Lcn, &Count, NULL, NULL, NULL))
        return -1;
    At = Lcn * Fix.Vcb->NtfsInfo.BytesPerCluster + Byte % Fix.Vcb->NtfsInfo.BytesPerCluster;
    for (i = From; i < NOps; i++)
        if (!Ops[i].Flush && Ops[i].Offset <= At && Ops[i].Offset + Ops[i].Length > At)
            return (LONG)i;
    return -1;
}

/* ---- on-disk state -------------------------------------------------- */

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

static ULONGLONG
RecordLsn(ULONGLONG MftIndex)
{
    PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    ULONGLONG Lsn = 0;
    if (NT_SUCCESS(ReadFileRecord(Fix.Vcb, MftIndex, Rec)))
        Lsn = Rec->Ntfs.Lsn;
    free(Rec);
    return Lsn;
}

/* One restart copy (0 or 1) from the disk, update sequence array undone. */
static BOOLEAN
ReadRestartCopy(ULONG Copy, NTFS_LFS_RESTART_AREA *Area)
{
    static UCHAR Page[LOG_PAGE];
    PNTFS_RECORD_HEADER Hdr = (PVOID)Page;
    ULONG Sector = LogSectorBytes, i;
    USHORT Off;

    if (!NT_SUCCESS(LfsReadLog(Copy * LOG_PAGE, Page, LOG_PAGE)) || memcmp(Page, "RSTR", 4))
        return FALSE;
    for (i = 1; i < Hdr->UsaCount; i++)
    {
        PUCHAR Tail = Page + i * Sector - 2;
        if (memcmp(Tail, Page + Hdr->UsaOffset, 2))
            return FALSE;
        memcpy(Tail, Page + Hdr->UsaOffset + 2 * i, 2);
    }
    memcpy(&Off, Page + 0x18, 2);
    memcpy(Area, Page + Off, sizeof(*Area));
    return TRUE;
}

/* The restart area recovery would use: the valid copy with the newest
 * CurrentLsn (the copies are written alternately). */
static BOOLEAN
ReadRestart(NTFS_LFS_RESTART_AREA *Area)
{
    NTFS_LFS_RESTART_AREA Other;
    BOOLEAN Have0 = ReadRestartCopy(0, Area), Have1 = ReadRestartCopy(1, &Other);

    if (Have1 && (!Have0 || Other.CurrentLsn > Area->CurrentLsn))
        *Area = Other;
    return Have0 || Have1;
}

/* The record a CurrentLsn names: its ThisLsn, read from the newest version
 * of the log page that holds it (the page, or its tail copy). */
static BOOLEAN
LsnNamesRecord(ULONG Bits, ULONGLONG Lsn)
{
    NTFS_LFS_RECORD_HEADER Rec;

    return LfsReadRecordHeader(Bits, Lsn, &Rec);
}

/* A metadata change of a file record: a new file, then its basic info. */
static ULONGLONG
Mutate(int n)
{
    WCHAR Path[32];
    FILE_BASIC_INFORMATION Basic;
    PFILE_OBJECT F;
    ULONGLONG Mft = 0;
    int k = 0;
    char Name[32];

    snprintf(Name, sizeof(Name), "\\wal%d", n);
    while ((Path[k] = (WCHAR)Name[k]) != 0) k++;
    if (!NT_SUCCESS(NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE, &F)))
        return 0;
    Mft = NtfsFixtureFcb(F)->MFTIndex;
    memset(&Basic, 0, sizeof(Basic));
    Basic.FileAttributes = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN;
    NtfsFixtureSetInformation(&Fix, F, FileBasicInformation, &Basic, sizeof(Basic), NULL, FALSE);
    NtfsFixtureClose(&Fix, F);
    return Mft;
}

int main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_lfs_wal.img";
    NTFS_LFS_RESTART_AREA Restart;
    ULONGLONG Mft, Lsn1, Lsn2, Lsn;
    ULONG i, Before;
    NTSTATUS Status;
    BOOLEAN Crossed = FALSE;

    if (!NT_SUCCESS(LfsMountFresh(Img, 512, 4096)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }
    Fix.IoHook = Record;

    /* 1. default on */
    EXPECT(Fix.Vcb->LfsWriter != NULL, "a writable mount carries a writer");
    EXPECT(NtfsLfsWriterEnabled(Fix.Vcb->LfsWriter), "logging is ON by default after mount");
    EXPECT(ReadRestart(&Restart) && (Restart.Flags & NTFS_LFS_RESTART_FLAG_CLEAN),
           "the restart area stays clean until something is logged");
    EXPECT(VolumeDirtyBit() == 0, "mounting with logging on does not dirty the volume");

    /* 2. enabling again is a no-op (the caller quiesces the volume) */
    ExAcquireResourceExclusiveLite(&Fix.Vcb->IoResource, TRUE);
    ExAcquireResourceExclusiveLite(&Fix.Vcb->DirResource, TRUE);
    Status = NtfsLfsEnableWriter(Fix.Vcb->LfsWriter);
    ExReleaseResourceLite(&Fix.Vcb->DirResource);
    ExReleaseResourceLite(&Fix.Vcb->IoResource);
    EXPECT(Status == STATUS_SUCCESS, "enable logging again");
    EXPECT(NtfsLfsWriterEnabled(Fix.Vcb->LfsWriter), "logging still ON");

    /* 3/4. WAL ordering and LSN stamping */
    Before = NOps;
    Mft = Mutate(1);
    Lsn1 = RecordLsn(Mft);
    EXPECT(Lsn1 != 0, "a logged change stamps a non-zero LSN");
    {
        LONG RecWrite = FirstRecordWrite(Mft, Before);
        LONG FirstLog = -1, FlushAfterLog = -1;
        for (i = Before; i < NOps && (LONG)i < RecWrite; i++)
        {
            if (FirstLog < 0 && IsLogWrite(&Ops[i]))
                FirstLog = (LONG)i;
            if (FirstLog >= 0 && Ops[i].Flush)
                FlushAfterLog = (LONG)i;
        }
        EXPECT(RecWrite >= 0, "the file record was written");
        EXPECT(FirstLog >= 0 && FirstLog < RecWrite, "log written BEFORE the metadata page");
        EXPECT(FlushAfterLog >= 0 && FlushAfterLog < RecWrite, "log flushed BEFORE the metadata page");
    }
    EXPECT(ReadRestart(&Restart), "restart readable");
    EXPECT((Restart.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) == 0, "restart dirty while logging");
    EXPECT(VolumeDirtyBit() == 0, "logging does not dirty the volume");
    Mft = Mutate(2);
    Lsn2 = RecordLsn(Mft);
    EXPECT(Lsn2 > Lsn1, "LSN advances with each change");
    /* The restart area is written when a session starts logging and at
     * checkpoints; the record a written file record names is on disk. */
    EXPECT(ReadRestart(&Restart) && !(Restart.Flags & NTFS_LFS_RESTART_FLAG_CLEAN), "restart dirty while logging");
    EXPECT(LsnNamesRecord(Restart.SeqNumberBits, Lsn2), "the file record's LSN names a record on disk");

    /* 5. cursor across RCRD pages */
    {
        ULONG Bits = Restart.SeqNumberBits;
        ULONG FirstPage = NtfsLfsLsnToOffset(Bits, Lsn2) / LOG_PAGE;
        for (i = 3; i < 40 && !Crossed; i++)
        {
            Mft = Mutate((int)i);
            Lsn = RecordLsn(Mft);
            EXPECT(Lsn > Lsn2, "LSN advances across emits");
            Lsn2 = Lsn;
            Crossed = NtfsLfsLsnToOffset(Bits, Lsn) / LOG_PAGE > FirstPage;
        }
        EXPECT(Crossed, "write cursor advanced onto a later RCRD page");
    }

    /* 6. dismount */
    Fix.IoHook = NULL;
    Status = NtfsFixtureDismount(&Fix);
    EXPECT(Status == STATUS_SUCCESS, "dismount flush succeeds");
    EXPECT(ReadRestartCopy(0, &Restart) && (Restart.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) != 0 &&
           ReadRestartCopy(1, &Restart) && (Restart.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) != 0,
           "dismount leaves both restart copies CLEAN");
    EXPECT(ReadRestart(&Restart), "restart readable after dismount");
    EXPECT(Restart.LastLsnDataLength == 0, "clean restart zeroes the landmark");
    EXPECT(Restart.CurrentLsn >= Lsn2, "clean restart CurrentLsn covers the last record");
    EXPECT(LsnNamesRecord(Restart.SeqNumberBits, Restart.CurrentLsn), "clean restart CurrentLsn names the last record");
    EXPECT(NtfsFixtureCheck(&Fix, "after logging") == 0, "volume consistent after logging");
    Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status) && !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY), "remounts writable");
    EXPECT(VolumeDirtyBit() == 0, "the volume was never marked dirty");
    NtfsFixtureDismount(&Fix);

    /* 7. A session that starts from a torn primary restart page (the valid
     * backup is newest) or from blank restart pages still leaves both
     * copies clean. */
    {
        static UCHAR Pair[2 * LOG_PAGE];
        NTFS_LFS_RESTART_AREA A0, A1;
        int Variant;

        for (Variant = 0; Variant < 2; Variant++)
        {
            memset(Pair, 0xFF, sizeof(Pair));
            if (Variant == 0)
            {
                /* The clean pair the last dismount left, its primary torn. */
                EXPECT(NT_SUCCESS(LfsReadLog(0, Pair, sizeof(Pair))), "read restart pages");
                Pair[LogSectorBytes - 1] ^= 1;
            }
            EXPECT(NT_SUCCESS(LfsWriteLog(LogBpc, 0, Pair, sizeof(Pair))), "write restart pages");
            Status = NtfsFixtureMount(&Fix);
            EXPECT(NT_SUCCESS(Status) && !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY), "mounts writable");
            if (!NT_SUCCESS(Status))
                break;
            Mutate(100 + Variant);
            NtfsFixtureDismount(&Fix);
            EXPECT(ReadRestartCopy(0, &A0) && (A0.Flags & NTFS_LFS_RESTART_FLAG_CLEAN) &&
                   ReadRestartCopy(1, &A1) && (A1.Flags & NTFS_LFS_RESTART_FLAG_CLEAN),
                   Variant == 0 ? "torn primary: both copies clean after the session"
                                : "blank restart: both copies clean after the session");
        }
    }
    NtfsFixtureDetach(&Fix);

    if (g_failures == 0)
    {
        printf("PASS: $LogFile write-ahead logging (default on, order, LSNs, cursor, clean dismount)\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_failures);
    return 1;
}
