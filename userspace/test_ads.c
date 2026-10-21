/*
 * Alternate-data-stream (ADS) tests for the ReactOS NTFS driver.
 *
 * 1. Unit-tests NtfsParseStreamPath (fcb.c): stream-suffix splitting,
 *    ":$DATA" normalization and invalid-syntax rejection.
 * 2. Formats an image with mkntfs, creates a base file with unnamed $DATA
 *    content, then exercises the attribute machinery: AddDataStream
 *    (sorted insert + collision), case-insensitive FindAttribute lookup,
 *    per-stream data independence, stream enumeration (the walk backing
 *    FileStreamInformation), resident->non-resident growth of a named
 *    stream, and NtfsDeleteStream (resident and non-resident victims).
 * 3. Drives the FCB layer the same way the create path does
 *    (NtfsParseStreamPath + NtfsGetFCBForFile): open-by-name of
 *    "file:stream", case-insensitive stream FCB reuse, missing-stream and
 *    invalid-name statuses, and the directory-ADS rejection.
 *
 * Usage: ./test_ads [image.img]   (default /tmp/test_ads.img, 64MB)
 */
/*
 * Ported to the upstream-based driver: every case goes through IRP_MJ_CREATE
 * and the other requests a program sends (ntfs_fixture: a volume formatted
 * by ntfslib's NtfsFormat, mounted by the driver).  The stream-path syntax is
 * judged by what an open of it does; stream identity by the FCB the open
 * lands on (FILE_OBJECT->FsContext) and by the data it reads.
 *
 * One expectation differs from the old driver's: a named stream on a
 * directory is legal NTFS (Windows creates and opens "dir:stream"), so
 * opening a missing one is STATUS_OBJECT_NAME_NOT_FOUND and creating it
 * succeeds; the old driver refused the syntax (a Windows deviation recorded
 * in the port's parity notes).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

static int g_failures = 0;

#define CHECK(cond, ...)                                            \
    do {                                                            \
        if (cond) {                                                 \
            printf("  PASS: " __VA_ARGS__);                         \
            printf("\n");                                           \
        } else {                                                    \
            printf("  FAIL: " __VA_ARGS__);                         \
            printf("\n");                                           \
            g_failures++;                                           \
        }                                                           \
    } while (0)

static NTFS_FIXTURE Fix;

static const UCHAR default_data[] = "default stream contents";
static const UCHAR stream_data[] = "named stream 'Stream' contents, longer";
static const UCHAR zeta_data[] = "zeta";

static void
W(const char *A, WCHAR *Out)
{
    while ((*Out++ = (WCHAR)(UCHAR)*A++) != 0)
        ;
}

/* IRP_MJ_CREATE of an ASCII path; Related may be NULL. */
static NTSTATUS
Create(PFILE_OBJECT Related, const char *Path, ULONG Disposition, ULONG Options, PFILE_OBJECT *F)
{
    WCHAR Buf[600];
    W(Path, Buf);
    *F = NULL;
    return NtfsFixtureCreate(&Fix, Related, Buf, FILE_ALL_ACCESS, FILE_ATTRIBUTE_NORMAL,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, Disposition,
                             Options | FILE_SYNCHRONOUS_IO_NONALERT, F, NULL);
}

static void
Close(PFILE_OBJECT F)
{
    if (F)
        NtfsFixtureClose(&Fix, F);
}

static NTSTATUS
WriteAll(PFILE_OBJECT F, const void *Data, ULONG Length)
{
    ULONG_PTR Done = 0;
    NTSTATUS Status = NtfsFixtureWrite(&Fix, F, 0, Data, Length, FALSE, &Done);
    return (NT_SUCCESS(Status) && Done != Length) ? STATUS_UNSUCCESSFUL : Status;
}

/* Reads a stream by path: its length, -1 if it doesn't open. */
static LONG
ReadStream(const char *Path, UCHAR *Buf, ULONG Size)
{
    FILE_STANDARD_INFORMATION Std;
    PFILE_OBJECT F;
    ULONG_PTR Done = 0;
    LONG Len = -1;

    if (!NT_SUCCESS(Create(NULL, Path, FILE_OPEN, 0, &F)))
        return -1;
    if (NT_SUCCESS(NtfsFixtureQueryInformation(&Fix, F, FileStandardInformation, &Std, sizeof(Std), NULL)))
    {
        Len = (LONG)Std.EndOfFile.QuadPart;
        if (Len > 0 && !NT_SUCCESS(NtfsFixtureRead(&Fix, F, 0, Buf, min((ULONG)Len, Size), FALSE, &Done)))
            Len = -1;
    }
    Close(F);
    return Len;
}

/* FileStreamInformation of a path, as "<default>!name!name...". */
static int
EnumStreams(const char *Path, char *Out, size_t OutSize)
{
    UCHAR Buf[4096];
    PFILE_STREAM_INFORMATION S = (PVOID)Buf;
    PFILE_OBJECT F;
    int n = 0;

    Out[0] = 0;
    if (!NT_SUCCESS(Create(NULL, Path, FILE_OPEN, 0, &F)))
        return -1;
    if (!NT_SUCCESS(NtfsFixtureQueryInformation(&Fix, F, FileStreamInformation, Buf, sizeof(Buf), NULL)))
    {
        Close(F);
        return -1;
    }
    for (;;)
    {
        char Name[300];
        ULONG i, Len = S->StreamNameLength / sizeof(WCHAR);
        for (i = 0; i < Len && i < sizeof(Name) - 1; i++)
            Name[i] = (char)S->StreamName[i];
        Name[i] = 0;
        if (n)
            strncat(Out, "!", OutSize - strlen(Out) - 1);
        if (!strcmp(Name, "::$DATA"))
            strncat(Out, "<default>", OutSize - strlen(Out) - 1);
        else
        {
            char *End = strstr(Name, ":$DATA");
            if (End) *End = 0;
            strncat(Out, Name + 1, OutSize - strlen(Out) - 1);
        }
        n++;
        if (S->NextEntryOffset == 0)
            break;
        S = (PVOID)((PUCHAR)S + S->NextEntryOffset);
    }
    Close(F);
    return n;
}

/* The path an FCB is filed under, for diagnostics. */
static const char *
FcbName(PFILE_OBJECT F)
{
    static char Buf[2][600];
    static int n;
    PNTFS_FCB Fcb = F->FsContext;
    char *B = Buf[n++ & 1];
    size_t i = 0, j;

    for (j = 0; Fcb->PathName[j] && i < 500; j++)
        B[i++] = (char)Fcb->PathName[j];
    B[i++] = '|';
    for (j = 0; Fcb->Stream[j] && i < 590; j++)
        B[i++] = (char)Fcb->Stream[j];
    B[i] = 0;
    return B;
}

/* ---- Phase 1: stream-path syntax, as opens see it ---- */

/* An open (FILE_OPEN_IF where Create, else FILE_OPEN) of Path must give
 * Expected; on success it must land on the FCB of SameAs (when given). */
static void
CheckOpen(PFILE_OBJECT Related, const char *Path, BOOLEAN CreateIt, NTSTATUS Expected, const char *SameAs)
{
    PFILE_OBJECT F, G;
    NTSTATUS Status = Create(Related, Path, CreateIt ? FILE_OPEN_IF : FILE_OPEN, 0, &F);

    if (Status != Expected)
    {
        CHECK(0, "open '%s' -> 0x%x (want 0x%x)", Path, (unsigned)Status, (unsigned)Expected);
        Close(F);
        return;
    }
    if (NT_SUCCESS(Status) && SameAs)
    {
        Status = Create(NULL, SameAs, FILE_OPEN, 0, &G);
        CHECK(NT_SUCCESS(Status) && G->FsContext == F->FsContext, "open '%s' is the stream '%s'", Path, SameAs);
        if (NT_SUCCESS(Status) && G->FsContext != F->FsContext)
            printf("        FCB '%s' vs FCB '%s'\n", FcbName(F), FcbName(G));
        Close(G);
    }
    else
        CHECK(1, "open '%s' -> 0x%x", Path, (unsigned)Status);
    Close(F);
}

static void
test_parser(void)
{
    char longname[300];
    PFILE_OBJECT F, Dir;
    int i;

    printf("\n=== Phase 1: stream-path syntax ===\n");
    Create(NULL, "\\dir", FILE_CREATE, FILE_DIRECTORY_FILE, &F); Close(F);
    Create(NULL, "\\dir\\relative", FILE_CREATE, FILE_DIRECTORY_FILE, &F); Close(F);
    Create(NULL, "\\dir\\relative\\file", FILE_CREATE, FILE_NON_DIRECTORY_FILE, &F); Close(F);
    Create(NULL, "\\d", FILE_CREATE, FILE_DIRECTORY_FILE, &F); Close(F);
    Create(NULL, "\\d\\sub", FILE_CREATE, FILE_DIRECTORY_FILE, &F); Close(F);

    CheckOpen(NULL, "\\dir\\file.txt", TRUE, STATUS_SUCCESS, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:Str", TRUE, STATUS_SUCCESS, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:Str:$DATA", FALSE, STATUS_SUCCESS, "\\dir\\file.txt:Str");
    CheckOpen(NULL, "\\dir\\file.txt:Str:$data", FALSE, STATUS_SUCCESS, "\\dir\\file.txt:Str");
    CheckOpen(NULL, "\\dir\\file.txt::$DATA", FALSE, STATUS_SUCCESS, "\\dir\\file.txt");
    CheckOpen(NULL, "\\dir\\file.txt::$data", FALSE, STATUS_SUCCESS, "\\dir\\file.txt");
    if (NT_SUCCESS(Create(NULL, "\\dir", FILE_OPEN, FILE_DIRECTORY_FILE, &Dir)))
    {
        CheckOpen(Dir, "file.txt:x:$DATA", TRUE, STATUS_SUCCESS, "\\dir\\file.txt:x");
        CheckOpen(Dir, "relative\\file:x", TRUE, STATUS_SUCCESS, "\\dir\\relative\\file:x");
        Close(Dir);
    }

    /* $INDEX_ALLOCATION - the directory stream: both spellings (empty
     * name and $I30), any case, open the directory itself... */
    CheckOpen(NULL, "\\d\\sub::$INDEX_ALLOCATION", FALSE, STATUS_SUCCESS, "\\d\\sub");
    CheckOpen(NULL, "\\d\\sub:$I30:$INDEX_ALLOCATION", FALSE, STATUS_SUCCESS, "\\d\\sub");
    CheckOpen(NULL, "\\d\\sub:$i30:$index_allocation", FALSE, STATUS_SUCCESS, "\\d\\sub");
    CheckOpen(NULL, "\\d\\sub::$index_allocation", FALSE, STATUS_SUCCESS, "\\d\\sub");
    /* ...but only those two names. */
    CheckOpen(NULL, "\\d\\sub:s:$INDEX_ALLOCATION", FALSE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\d\\sub:$I3:$INDEX_ALLOCATION", FALSE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\d\\sub:$I300:$INDEX_ALLOCATION", FALSE, STATUS_OBJECT_NAME_INVALID, NULL);
    /* "$I30" without a type suffix is just a named $DATA stream. */
    CheckOpen(NULL, "\\dir\\file.txt:$I30", TRUE, STATUS_SUCCESS, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:$I30:$DATA", FALSE, STATUS_SUCCESS, "\\dir\\file.txt:$I30");

    CheckOpen(NULL, "\\dir\\file.txt:", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt::", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:a:b", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:a:b:c", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\di:r\\file", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:st*r", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:st?r", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);

    /* Every other $TYPE is not openable ([MS-FSCC] 2.1.5). */
    CheckOpen(NULL, "\\dir\\file.txt::$BITMAP", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt:s:$BITMAP", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt::$EA", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt::$ATTRIBUTE_LIST", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt::$REPARSE_POINT", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt::$LOGGED_UTILITY_STREAM", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt::$JUNK", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\dir\\file.txt::$DATA2", TRUE, STATUS_OBJECT_NAME_INVALID, NULL);

    /* 255-char stream name is legal, 256 is not. */
    memset(longname, 0, sizeof(longname));
    strcpy(longname, "\\f:");
    for (i = 0; i < 255; i++) longname[3 + i] = 'a';
    CheckOpen(NULL, longname, TRUE, STATUS_SUCCESS, NULL);
    longname[3 + 255] = 'a';
    longname[3 + 256] = '\0';
    CheckOpen(NULL, longname, TRUE, STATUS_OBJECT_NAME_INVALID, NULL);
}

/* ---- main ---- */

int main(int argc, char *argv[])
{
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_ads.img";
    UCHAR buf[8192], big[4096];
    char streams[512];
    PFILE_OBJECT F, Plain = NULL, First = NULL;
    NTSTATUS Status;
    int nstreams;
    unsigned i;

    if (NtfsFixtureFormat(imgpath, 64ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, imgpath, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "could not format/mount %s\n", imgpath);
        return 2;
    }

    test_parser();

    /* ---- Phase 2: base file, streams created, collision ---- */
    printf("\n=== Phase 2: create streams ===\n");
    Status = Create(NULL, "\\ads.txt", FILE_CREATE, FILE_NON_DIRECTORY_FILE, &F);
    CHECK(NT_SUCCESS(Status), "create base file ads.txt (0x%x)", (unsigned)Status);
    Status = WriteAll(F, default_data, sizeof(default_data));
    CHECK(NT_SUCCESS(Status), "write unnamed $DATA (0x%x)", (unsigned)Status);
    Close(F);
    Status = Create(NULL, "\\subdir", FILE_CREATE, FILE_DIRECTORY_FILE, &F);
    CHECK(NT_SUCCESS(Status), "create subdir (0x%x)", (unsigned)Status);
    Close(F);
    Status = Create(NULL, "\\ads.txt:Stream", FILE_CREATE, 0, &F);
    CHECK(NT_SUCCESS(Status), "create stream 'Stream' (0x%x)", (unsigned)Status);
    if (NT_SUCCESS(Status)) { CHECK(NT_SUCCESS(WriteAll(F, stream_data, sizeof(stream_data))), "write 'Stream'"); Close(F); }
    Status = Create(NULL, "\\ads.txt:zeta", FILE_CREATE, 0, &F);
    CHECK(NT_SUCCESS(Status), "create stream 'zeta' (0x%x)", (unsigned)Status);
    if (NT_SUCCESS(Status)) { CHECK(NT_SUCCESS(WriteAll(F, zeta_data, sizeof(zeta_data))), "write 'zeta'"); Close(F); }
    Status = Create(NULL, "\\ads.txt:Alpha", FILE_CREATE, 0, &F);
    CHECK(NT_SUCCESS(Status), "create stream 'Alpha' (0x%x)", (unsigned)Status);
    Close(F);
    Status = Create(NULL, "\\ads.txt:sTrEaM", FILE_CREATE, 0, &F);
    CHECK(Status == STATUS_OBJECT_NAME_COLLISION, "creating an existing stream (any case) collides (0x%x)",
          (unsigned)Status);
    Close(F);

    /* ---- Phase 3: lookups, enumeration, independence (from the disk) ---- */
    printf("\n=== Phase 3: lookups, enumeration, data independence ===\n");
    CHECK(NT_SUCCESS(NtfsFixtureDismount(&Fix)) && NT_SUCCESS(NtfsFixtureMount(&Fix)), "remount");
    CHECK(ReadStream("\\ads.txt:Stream", buf, sizeof(buf)) == sizeof(stream_data) &&
          !memcmp(buf, stream_data, sizeof(stream_data)), "'Stream' exact case reads its data");
    CHECK(ReadStream("\\ads.txt:STREAM", buf, sizeof(buf)) == sizeof(stream_data) &&
          !memcmp(buf, stream_data, sizeof(stream_data)), "'STREAM' case-insensitive reads 'Stream'");
    CHECK(ReadStream("\\ads.txt:missing", buf, sizeof(buf)) == -1, "missing stream does not open");
    Status = Create(NULL, "\\ads.txt:missing", FILE_OPEN, 0, &F);
    CHECK(Status == STATUS_OBJECT_NAME_NOT_FOUND, "missing stream -> STATUS_OBJECT_NAME_NOT_FOUND (0x%x)",
          (unsigned)Status);
    Close(F);
    nstreams = EnumStreams("\\ads.txt", streams, sizeof(streams));
    CHECK(nstreams == 4 && strcmp(streams, "<default>!Alpha!Stream!zeta") == 0,
          "FileStreamInformation lists 4 streams in order (%d: %s)", nstreams, streams);
    CHECK(ReadStream("\\ads.txt", buf, sizeof(buf)) == sizeof(default_data) &&
          !memcmp(buf, default_data, sizeof(default_data)), "default stream intact");
    CHECK(ReadStream("\\ads.txt:zeta", buf, sizeof(buf)) == sizeof(zeta_data) &&
          !memcmp(buf, zeta_data, sizeof(zeta_data)), "'zeta' independent");
    CHECK(ReadStream("\\ads.txt:Alpha", buf, sizeof(buf)) == 0, "'Alpha' empty");

    /* ---- Phase 4: resident -> non-resident growth of a named stream ---- */
    printf("\n=== Phase 4: named stream growth ===\n");
    for (i = 0; i < sizeof(big); i++)
        big[i] = (UCHAR)(i * 7 + 3);
    Status = Create(NULL, "\\ads.txt:Big", FILE_CREATE, 0, &F);
    CHECK(NT_SUCCESS(Status), "create 'Big' (0x%x)", (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        CHECK(NT_SUCCESS(WriteAll(F, "small", 5)), "write 'Big' resident");
        CHECK(NT_SUCCESS(WriteAll(F, big, sizeof(big))), "grow 'Big' to 4096 bytes");
        Close(F);
    }
    {
        PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
        PNTFS_ATTR_CONTEXT Ctx = NULL;
        Create(NULL, "\\ads.txt", FILE_OPEN, 0, &F);
        Status = F ? ReadFileRecord(Fix.Vcb, NtfsFixtureFcb(F)->MFTIndex, Rec) : STATUS_UNSUCCESSFUL;
        if (NT_SUCCESS(Status))
            Status = FindAttribute(Fix.Vcb, Rec, AttributeData, L"Big", 3, &Ctx, NULL);
        CHECK(NT_SUCCESS(Status) && Ctx->pRecord->IsNonResident, "'Big' is non-resident on disk (0x%x)",
              (unsigned)Status);
        if (Ctx) ReleaseAttributeContext(Ctx);
        free(Rec);
        Close(F);
    }
    CHECK(ReadStream("\\ads.txt:BIG", buf, sizeof(buf)) == 4096 && !memcmp(buf, big, 4096),
          "'BIG' reads the 4096 grown bytes");
    CHECK(ReadStream("\\ads.txt", buf, sizeof(buf)) == sizeof(default_data) &&
          !memcmp(buf, default_data, sizeof(default_data)), "default stream untouched by growth");

    /* ---- Phase 5/6: opens through the FCB layer ---- */
    printf("\n=== Phase 6: per-stream FCBs ===\n");
    Create(NULL, "\\ads.txt", FILE_OPEN, 0, &Plain);
    Create(NULL, "\\ads.txt:Stream", FILE_OPEN, 0, &First);
    Status = Create(NULL, "\\ads.txt:sTREAM", FILE_OPEN, 0, &F);
    CHECK(NT_SUCCESS(Status) && First && F->FsContext == First->FsContext,
          "case-insensitive reopen shares the stream FCB");
    Close(F);
    CHECK(Plain && First && Plain->FsContext != First->FsContext, "default-stream FCB distinct from named-stream FCB");
    CHECK(Plain && First && NtfsFixtureFcb(Plain)->RFCB.FileSize.QuadPart !=
                            NtfsFixtureFcb(First)->RFCB.FileSize.QuadPart,
          "per-stream FCB sizes are independent");
    Close(Plain);
    Close(First);

    /* Share access is the stream's: a second open of a stream opened
     * without sharing is a sharing violation, whatever the spelling --
     * the default stream's (the control) and a named one's. */
    {
        WCHAR Path[64];
        PFILE_OBJECT Excl = NULL, Second = NULL;
        W("\\ads.txt", Path);
        Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_DATA | SYNCHRONIZE, 0, 0, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Excl, NULL);
        CHECK(NT_SUCCESS(Status), "open default stream without sharing (0x%x)", (unsigned)Status);
        W("\\ADS.TXT::$DATA", Path);
        Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_DATA | SYNCHRONIZE, 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Second, NULL);
        CHECK(Status == STATUS_SHARING_VIOLATION, "second open of the default stream -> STATUS_SHARING_VIOLATION (0x%x)",
              (unsigned)Status);
        if (NT_SUCCESS(Status)) Close(Second);
        Close(Excl);

        W("\\ads.txt:Stream", Path);
        Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_DATA | SYNCHRONIZE, 0, 0, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Excl, NULL);
        CHECK(NT_SUCCESS(Status), "open 'Stream' without sharing (0x%x)", (unsigned)Status);
        W("\\ads.txt:Stream", Path);
        Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_DATA | SYNCHRONIZE, 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Second, NULL);
        CHECK(Status == STATUS_SHARING_VIOLATION, "second open of 'Stream' -> STATUS_SHARING_VIOLATION (0x%x)",
              (unsigned)Status);
        if (NT_SUCCESS(Status)) Close(Second);
        W("\\ads.txt:STREAM:$DATA", Path);
        Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_DATA | SYNCHRONIZE, 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Second, NULL);
        CHECK(Status == STATUS_SHARING_VIOLATION, "open of 'STREAM:$DATA' -> STATUS_SHARING_VIOLATION (0x%x)",
              (unsigned)Status);
        if (NT_SUCCESS(Status)) Close(Second);
        Close(Excl);
    }

    printf("\n=== Phase 6b: typed / directory opens ===\n");
    CheckOpen(NULL, "\\subdir", FALSE, STATUS_SUCCESS, NULL);
    CheckOpen(NULL, "\\subdir::$INDEX_ALLOCATION", FALSE, STATUS_SUCCESS, "\\subdir");
    CheckOpen(NULL, "\\subdir:$I30:$INDEX_ALLOCATION", FALSE, STATUS_SUCCESS, "\\subdir");
    CheckOpen(NULL, "\\subdir:$i30:$index_allocation", FALSE, STATUS_SUCCESS, "\\subdir");
    CheckOpen(NULL, "\\subdir:x:$INDEX_ALLOCATION", FALSE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\ads.txt::$INDEX_ALLOCATION", FALSE, STATUS_NOT_A_DIRECTORY, NULL);
    CheckOpen(NULL, "\\subdir::$DATA", FALSE, STATUS_FILE_IS_A_DIRECTORY, NULL);
    CheckOpen(NULL, "\\ads.txt:Stream:$BAD", FALSE, STATUS_OBJECT_NAME_INVALID, NULL);
    CheckOpen(NULL, "\\ads.txt:s1:$BITMAP", FALSE, STATUS_OBJECT_NAME_INVALID, NULL);
    /* A directory can carry named streams (Windows creates them). */
    CheckOpen(NULL, "\\subdir:Stream", FALSE, STATUS_OBJECT_NAME_NOT_FOUND, NULL);
    CheckOpen(NULL, "\\subdir:Stream", TRUE, STATUS_SUCCESS, NULL);

    /* ---- Phase 7: stream deletion ---- */
    printf("\n=== Phase 7: delete streams ===\n");
    {
        FILE_DISPOSITION_INFORMATION Disp = { TRUE };
        Status = Create(NULL, "\\ads.txt:zeta", FILE_OPEN, 0, &F);
        if (NT_SUCCESS(Status))
        {
            Status = NtfsFixtureSetInformation(&Fix, F, FileDispositionInformation, &Disp, sizeof(Disp), NULL, FALSE);
            Close(F);
        }
        CHECK(NT_SUCCESS(Status), "delete resident stream 'zeta' (0x%x)", (unsigned)Status);
        CHECK(ReadStream("\\ads.txt:zeta", buf, sizeof(buf)) == -1, "'zeta' gone");
        Status = Create(NULL, "\\ads.txt:Big", FILE_OPEN, 0, &F);
        if (NT_SUCCESS(Status))
        {
            Status = NtfsFixtureSetInformation(&Fix, F, FileDispositionInformation, &Disp, sizeof(Disp), NULL, FALSE);
            Close(F);
        }
        CHECK(NT_SUCCESS(Status), "delete non-resident stream 'Big' (0x%x)", (unsigned)Status);
        CHECK(ReadStream("\\ads.txt:Big", buf, sizeof(buf)) == -1, "'Big' gone");
    }
    CHECK(NT_SUCCESS(NtfsFixtureDismount(&Fix)) && NT_SUCCESS(NtfsFixtureMount(&Fix)), "remount");
    nstreams = EnumStreams("\\ads.txt", streams, sizeof(streams));
    CHECK(nstreams == 3 && strcmp(streams, "<default>!Alpha!Stream") == 0,
          "3 streams remain after deletes (%d: %s)", nstreams, streams);
    CHECK(ReadStream("\\ads.txt", buf, sizeof(buf)) == sizeof(default_data) &&
          !memcmp(buf, default_data, sizeof(default_data)), "default stream intact after deletes");
    CHECK(ReadStream("\\ads.txt:Stream", buf, sizeof(buf)) == sizeof(stream_data) &&
          !memcmp(buf, stream_data, sizeof(stream_data)), "'Stream' intact after deletes");
    Status = Create(NULL, "\\ads.txt:zeta", FILE_OPEN, 0, &F);
    CHECK(Status == STATUS_OBJECT_NAME_NOT_FOUND, "deleting again: nothing to open (0x%x)", (unsigned)Status);
    Close(F);

    CHECK(NT_SUCCESS(NtfsFixtureDismount(&Fix)), "dismount");
    CHECK(NtfsFixtureCheck(&Fix, "after ADS") == 0, "volume consistent after ADS work");
    NtfsFixtureDetach(&Fix);

    printf("\n========================================\n");
    if (g_failures == 0)
    {
        printf("All ADS tests PASSED\n");
        return 0;
    }
    printf("%d test(s) FAILED\n", g_failures);
    return 1;
}
