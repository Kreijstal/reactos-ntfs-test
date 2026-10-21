/*
 * IRP_MJ_SET_INFORMATION classes the old driver handled and ntfs-port
 * answered with STATUS_NOT_IMPLEMENTED:
 *
 * FilePositionInformation (MS-FSA 2.1.5.14.9).  The I/O manager answers it
 * itself only for a synchronous file object; any other handle reaches the
 * file system.  A short buffer is STATUS_INFO_LENGTH_MISMATCH, an offset not
 * a multiple of the sector size on a no-intermediate-buffering open is
 * STATUS_INVALID_PARAMETER (offset unchanged), otherwise the file object's
 * CurrentByteOffset becomes the new offset, which the query class returns.
 *
 * FileDispositionInformationEx (MS-FSCC 2.4.11, MS-FSA 2.1.5.14.3):
 *   DELETE                 marks the file delete-pending; gone after the last close
 *   DO_NOT_DELETE (0)      clears it again
 *   read-only file         STATUS_CANNOT_DELETE unless IGNORE_READONLY_ATTRIBUTE
 *   ON_CLOSE               sets/clears the handle's delete-on-close (a
 *                          FILE_DELETE_ON_CLOSE open with ON_CLOSE alone keeps the file)
 *   POSIX_SEMANTICS        honoured when this is the file's only handle; with other
 *                          handles open the name can't be unlinked early here, so
 *                          STATUS_NOT_SUPPORTED and nothing changes
 *   FORCE_IMAGE_SECTION_CHECK  accepted (the image section is always checked)
 *   an undefined flag      STATUS_NOT_SUPPORTED
 *   short buffer           STATUS_INFO_LENGTH_MISMATCH
 *   non-empty directory    STATUS_DIRECTORY_NOT_EMPTY
 */
#include "hl_common.h"

static NTFS_FIXTURE Fix;

#define ALL_SHARE (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

static NTSTATUS
OpenFile(PCWSTR Path, ULONG Options, PFILE_OBJECT *F)
{
    return NtfsFixtureCreate(&Fix, NULL, Path, FILE_ALL_ACCESS, 0, ALL_SHARE, FILE_OPEN,
                             Options, F, NULL);
}

static NTSTATUS
MakeFile(PCWSTR Path, ULONG Attributes)
{
    PFILE_OBJECT F;
    NTSTATUS Status;

    Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_ALL_ACCESS, Attributes, ALL_SHARE,
                               FILE_CREATE, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                               &F, NULL);
    if (NT_SUCCESS(Status))
        NtfsFixtureClose(&Fix, F);
    return Status;
}

static BOOLEAN
Exists(PCWSTR Path)
{
    PFILE_OBJECT F;

    if (!NT_SUCCESS(NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_ATTRIBUTES, 0, ALL_SHARE,
                                      FILE_OPEN, 0, &F, NULL)))
        return FALSE;
    NtfsFixtureClose(&Fix, F);
    return TRUE;
}

static NTSTATUS
SetPosition(PFILE_OBJECT F, LONGLONG Offset, ULONG Length)
{
    FILE_POSITION_INFORMATION Info;

    Info.CurrentByteOffset.QuadPart = Offset;
    return NtfsFixtureSetInformation(&Fix, F, FilePositionInformation, &Info, Length, NULL, FALSE);
}

static NTSTATUS
SetDisposition(PFILE_OBJECT F, ULONG Flags)
{
    FILE_DISPOSITION_INFORMATION_EX Info;

    Info.Flags = Flags;
    return NtfsFixtureSetInformation(&Fix, F, FileDispositionInformationEx, &Info, sizeof(Info),
                                     NULL, FALSE);
}

static BOOLEAN
DeletePending(PFILE_OBJECT F)
{
    FILE_STANDARD_INFORMATION Info;

    memset(&Info, 0, sizeof(Info));
    NtfsFixtureQueryInformation(&Fix, F, FileStandardInformation, &Info, sizeof(Info), NULL);
    return Info.DeletePending;
}

static void
TestPosition(void)
{
    FILE_POSITION_INFORMATION Query;
    PFILE_OBJECT F;
    NTSTATUS Status;

    CHECK(NT_SUCCESS(MakeFile(L"\\pos", 0)), "create pos");

    /* A non-synchronous handle: the I/O manager passes the class down */
    Status = OpenFile(L"\\pos", FILE_NON_DIRECTORY_FILE, &F);
    CHECK(NT_SUCCESS(Status), "open pos 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    Status = SetPosition(F, 1234, sizeof(FILE_POSITION_INFORMATION));
    CHECK(Status == STATUS_SUCCESS, "set position: 0x%x, expected STATUS_SUCCESS", (unsigned)Status);
    CHECK(F->CurrentByteOffset.QuadPart == 1234, "CurrentByteOffset %lld, expected 1234",
          (long long)F->CurrentByteOffset.QuadPart);
    memset(&Query, 0xcc, sizeof(Query));
    Status = NtfsFixtureQueryInformation(&Fix, F, FilePositionInformation, &Query, sizeof(Query), NULL);
    CHECK(Status == STATUS_SUCCESS && Query.CurrentByteOffset.QuadPart == 1234,
          "query position: 0x%x %lld", (unsigned)Status, (long long)Query.CurrentByteOffset.QuadPart);
    Status = SetPosition(F, 99, sizeof(FILE_POSITION_INFORMATION) - 1);
    CHECK(Status == STATUS_INFO_LENGTH_MISMATCH, "short position buffer: 0x%x", (unsigned)Status);
    CHECK(F->CurrentByteOffset.QuadPart == 1234, "short buffer left the offset alone");
    NtfsFixtureClose(&Fix, F);

    /* No intermediate buffering: the offset must be sector aligned */
    Status = OpenFile(L"\\pos", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
    CHECK(NT_SUCCESS(Status), "open pos unbuffered 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    Status = SetPosition(F, Fix.Vcb->NtfsInfo.BytesPerSector + 1, sizeof(FILE_POSITION_INFORMATION));
    CHECK(Status == STATUS_INVALID_PARAMETER, "unaligned unbuffered position: 0x%x, expected STATUS_INVALID_PARAMETER",
          (unsigned)Status);
    CHECK(F->CurrentByteOffset.QuadPart == 0, "unaligned position left the offset alone (%lld)",
          (long long)F->CurrentByteOffset.QuadPart);
    Status = SetPosition(F, 2 * Fix.Vcb->NtfsInfo.BytesPerSector, sizeof(FILE_POSITION_INFORMATION));
    CHECK(Status == STATUS_SUCCESS, "aligned unbuffered position: 0x%x", (unsigned)Status);
    CHECK(F->CurrentByteOffset.QuadPart == 2 * Fix.Vcb->NtfsInfo.BytesPerSector, "aligned offset set");
    NtfsFixtureClose(&Fix, F);
}

static void
TestDispositionEx(void)
{
    PFILE_OBJECT F, G, D;
    NTSTATUS Status;
    FILE_DISPOSITION_INFORMATION_EX Short;

    /* DELETE, then gone after the last close */
    CHECK(NT_SUCCESS(MakeFile(L"\\d1", 0)), "create d1");
    if (NT_SUCCESS(OpenFile(L"\\d1", FILE_NON_DIRECTORY_FILE, &F)))
    {
        Status = SetDisposition(F, FILE_DISPOSITION_DELETE);
        CHECK(Status == STATUS_SUCCESS, "Ex DELETE: 0x%x, expected STATUS_SUCCESS", (unsigned)Status);
        CHECK(DeletePending(F), "Ex DELETE: DeletePending");
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(!Exists(L"\\d1"), "Ex DELETE: d1 gone after close");

    /* DELETE, then DO_NOT_DELETE */
    CHECK(NT_SUCCESS(MakeFile(L"\\d2", 0)), "create d2");
    if (NT_SUCCESS(OpenFile(L"\\d2", FILE_NON_DIRECTORY_FILE, &F)))
    {
        CHECK(SetDisposition(F, FILE_DISPOSITION_DELETE) == STATUS_SUCCESS, "d2 DELETE");
        Status = SetDisposition(F, FILE_DISPOSITION_DO_NOT_DELETE);
        CHECK(Status == STATUS_SUCCESS, "Ex DO_NOT_DELETE: 0x%x", (unsigned)Status);
        CHECK(!DeletePending(F), "Ex DO_NOT_DELETE cleared DeletePending");
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(Exists(L"\\d2"), "Ex DO_NOT_DELETE: d2 kept");

    /* Read-only */
    CHECK(NT_SUCCESS(MakeFile(L"\\d3", FILE_ATTRIBUTE_READONLY)), "create read-only d3");
    if (NT_SUCCESS(NtfsFixtureCreate(&Fix, NULL, L"\\d3", DELETE | FILE_READ_ATTRIBUTES, 0, ALL_SHARE,
                                     FILE_OPEN, FILE_NON_DIRECTORY_FILE, &F, NULL)))
    {
        Status = SetDisposition(F, FILE_DISPOSITION_DELETE);
        CHECK(Status == STATUS_CANNOT_DELETE, "Ex DELETE read-only: 0x%x, expected STATUS_CANNOT_DELETE",
              (unsigned)Status);
        Status = SetDisposition(F, FILE_DISPOSITION_DELETE | FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE);
        CHECK(Status == STATUS_SUCCESS, "Ex DELETE|IGNORE_READONLY: 0x%x, expected STATUS_SUCCESS",
              (unsigned)Status);
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(!Exists(L"\\d3"), "Ex IGNORE_READONLY: d3 gone after close");

    /* ON_CLOSE without DELETE clears a FILE_DELETE_ON_CLOSE open's delete */
    if (NT_SUCCESS(NtfsFixtureCreate(&Fix, NULL, L"\\d4", FILE_ALL_ACCESS, 0, ALL_SHARE, FILE_CREATE,
                                     FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE, &F, NULL)))
    {
        Status = SetDisposition(F, FILE_DISPOSITION_ON_CLOSE);
        CHECK(Status == STATUS_SUCCESS, "Ex ON_CLOSE: 0x%x, expected STATUS_SUCCESS", (unsigned)Status);
        NtfsFixtureClose(&Fix, F);
        CHECK(Exists(L"\\d4"), "Ex ON_CLOSE cleared delete-on-close: d4 kept");
    }
    else
        CHECK(FALSE, "create d4 delete-on-close");

    /* ON_CLOSE|DELETE sets delete-on-close on a plain open */
    CHECK(NT_SUCCESS(MakeFile(L"\\d5", 0)), "create d5");
    if (NT_SUCCESS(OpenFile(L"\\d5", FILE_NON_DIRECTORY_FILE, &F)))
    {
        Status = SetDisposition(F, FILE_DISPOSITION_DELETE | FILE_DISPOSITION_ON_CLOSE);
        CHECK(Status == STATUS_SUCCESS, "Ex DELETE|ON_CLOSE: 0x%x", (unsigned)Status);
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(!Exists(L"\\d5"), "Ex DELETE|ON_CLOSE: d5 gone after close");

    /* POSIX on the only handle */
    CHECK(NT_SUCCESS(MakeFile(L"\\d6", 0)), "create d6");
    if (NT_SUCCESS(OpenFile(L"\\d6", FILE_NON_DIRECTORY_FILE, &F)))
    {
        Status = SetDisposition(F, FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS |
                                   FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK);
        CHECK(Status == STATUS_SUCCESS, "Ex DELETE|POSIX single handle: 0x%x", (unsigned)Status);
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(!Exists(L"\\d6"), "Ex POSIX: d6 gone after close");

    /* POSIX with another handle open: not something this driver can do */
    CHECK(NT_SUCCESS(MakeFile(L"\\d7", 0)), "create d7");
    if (NT_SUCCESS(OpenFile(L"\\d7", FILE_NON_DIRECTORY_FILE, &F)))
    {
        if (NT_SUCCESS(OpenFile(L"\\d7", FILE_NON_DIRECTORY_FILE, &G)))
        {
            Status = SetDisposition(F, FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS);
            CHECK(Status == STATUS_NOT_SUPPORTED, "Ex POSIX with two handles: 0x%x, expected STATUS_NOT_SUPPORTED",
                  (unsigned)Status);
            CHECK(!DeletePending(F), "Ex POSIX refused: not delete-pending");
            NtfsFixtureClose(&Fix, G);
        }
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(Exists(L"\\d7"), "Ex POSIX refused: d7 kept");

    /* An undefined flag, a short buffer */
    if (NT_SUCCESS(OpenFile(L"\\d7", FILE_NON_DIRECTORY_FILE, &F)))
    {
        Status = SetDisposition(F, FILE_DISPOSITION_DELETE | 0x100);
        CHECK(Status == STATUS_NOT_SUPPORTED, "Ex undefined flag: 0x%x, expected STATUS_NOT_SUPPORTED",
              (unsigned)Status);
        Short.Flags = FILE_DISPOSITION_DELETE;
        Status = NtfsFixtureSetInformation(&Fix, F, FileDispositionInformationEx, &Short,
                                           sizeof(Short) - 1, NULL, FALSE);
        CHECK(Status == STATUS_INFO_LENGTH_MISMATCH, "Ex short buffer: 0x%x", (unsigned)Status);
        CHECK(!DeletePending(F), "refused requests left d7 alone");
        NtfsFixtureClose(&Fix, F);
    }
    CHECK(Exists(L"\\d7"), "d7 kept");

    /* A directory that still holds a file */
    CHECK(NT_SUCCESS(HlCreateDirectory(&Fix, "\\dir")), "create dir");
    CHECK(NT_SUCCESS(MakeFile(L"\\dir\\child", 0)), "create dir\\child");
    if (NT_SUCCESS(OpenFile(L"\\dir", FILE_DIRECTORY_FILE, &D)))
    {
        Status = SetDisposition(D, FILE_DISPOSITION_DELETE);
        CHECK(Status == STATUS_DIRECTORY_NOT_EMPTY, "Ex DELETE non-empty dir: 0x%x", (unsigned)Status);
        NtfsFixtureClose(&Fix, D);
    }
    CHECK(Exists(L"\\dir\\child"), "dir\\child kept");
}

int
main(int argc, char **argv)
{
    const char *ImagePath = argc > 1 ? argv[1] : "/tmp/test_setinfo_classes.img";
    NTSTATUS Status;

    if (NtfsFixtureFormat(ImagePath, 16ULL << 20, 512, 512, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, ImagePath, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }

    TestPosition();
    TestDispositionEx();

    Status = NtfsFixtureDismount(&Fix);
    CHECK(NT_SUCCESS(Status), "dismount 0x%x", (unsigned)Status);
    CHECK(NtfsFixtureCheck(&Fix, "after set-information") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);

    if (g_fail)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: FilePositionInformation and FileDispositionInformationEx\n");
    return 0;
}
