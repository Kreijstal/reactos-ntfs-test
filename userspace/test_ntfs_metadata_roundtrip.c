/*
 * Reparse-point and object-ID round trips through the driver's FSCTLs.
 *
 * Formats a volume with ntfslib's NtfsFormat, mounts it with the driver and,
 * on a new directory and a new file:
 *
 *   reparse point ($REPARSE_POINT, IO_REPARSE_TAG_MOUNT_POINT, directory)
 *     (b) FSCTL_GET_REPARSE_POINT before any set: STATUS_NOT_A_REPARSE_POINT
 *     (a) FSCTL_SET_REPARSE_POINT, then GET returns the same tag and the
 *         same data bytes
 *     (c) FSCTL_DELETE_REPARSE_POINT, then GET: STATUS_NOT_A_REPARSE_POINT
 *   object ID ($OBJECT_ID, indexed in \$Extend\$ObjId:$O)
 *     (b) FSCTL_GET_OBJECT_ID before any set: STATUS_OBJECTID_NOT_FOUND
 *     (a) FSCTL_SET_OBJECT_ID, then GET returns the same 16 bytes
 *     (c) FSCTL_DELETE_OBJECT_ID, then GET: STATUS_OBJECTID_NOT_FOUND
 * Each set state is also checked after a dismount and remount, and the
 * volume must stay consistent for ntfslib's checker.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

static int g_fail = 0;
#define EXPECT(cond, msg, ...) do {                                 \
    if (!(cond)) {                                                  \
        fprintf(stderr, "FAIL[%s]: " msg "\n", __func__, ##__VA_ARGS__); \
        g_fail++;                                                   \
    }                                                               \
} while (0)

static NTFS_FIXTURE Fix;

static NTSTATUS
Remount(void)
{
    NTSTATUS Status = NtfsFixtureDismount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    return Status;
}

/* A mount point to \??\C:\Target, print name "C:\Target". */
static ULONG
BuildMountPoint(PREPARSE_DATA_BUFFER R, ULONG Size)
{
    static const WCHAR Sub[] = L"\\??\\C:\\Target";
    static const WCHAR Print[] = L"C:\\Target";
    USHORT SubLen = sizeof(Sub) - sizeof(WCHAR), PrintLen = sizeof(Print) - sizeof(WCHAR);
    PWCHAR Path;

    memset(R, 0, Size);
    R->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    R->MountPointReparseBuffer.SubstituteNameOffset = 0;
    R->MountPointReparseBuffer.SubstituteNameLength = SubLen;
    R->MountPointReparseBuffer.PrintNameOffset = SubLen + sizeof(WCHAR);
    R->MountPointReparseBuffer.PrintNameLength = PrintLen;
    Path = R->MountPointReparseBuffer.PathBuffer;
    memcpy(Path, Sub, sizeof(Sub));
    memcpy((PUCHAR)Path + SubLen + sizeof(WCHAR), Print, sizeof(Print));
    R->ReparseDataLength = (USHORT)(FIELD_OFFSET(REPARSE_DATA_BUFFER, MountPointReparseBuffer.PathBuffer) -
                                    FIELD_OFFSET(REPARSE_DATA_BUFFER, GenericReparseBuffer) +
                                    SubLen + sizeof(WCHAR) + PrintLen + sizeof(WCHAR));
    return REPARSE_DATA_BUFFER_HEADER_SIZE + R->ReparseDataLength;
}

static NTSTATUS
GetReparse(PCWSTR Path, PUCHAR Out, ULONG OutLength, PULONG_PTR Returned)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        FILE_OPEN, FILE_OPEN_REPARSE_POINT |
                                        FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    *Returned = 0;
    Status = NtfsFixtureFsctl(&Fix, F, FSCTL_GET_REPARSE_POINT, NULL, 0, Out, OutLength, Returned);
    NtfsFixtureClose(&Fix, F);
    return Status;
}

static NTSTATUS
ReparseFsctl(PCWSTR Path, ULONG Code, PVOID In, ULONG InLength)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA |
                                        SYNCHRONIZE, 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        FILE_OPEN, FILE_OPEN_REPARSE_POINT |
                                        FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(&Fix, F, Code, In, InLength, NULL, 0, NULL);
    NtfsFixtureClose(&Fix, F);
    return Status;
}

static void
TestReparseRoundTrip(void)
{
    UCHAR SetBuf[MAXIMUM_REPARSE_DATA_BUFFER_SIZE], GetBuf[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    PREPARSE_DATA_BUFFER Set = (PVOID)SetBuf, Got = (PVOID)GetBuf;
    REPARSE_GUID_DATA_BUFFER Del;
    PFILE_OBJECT Dir;
    ULONG SetLength;
    ULONG_PTR Returned;
    NTSTATUS Status;

    Status = NtfsFixtureCreateFile(&Fix, L"\\rp", FILE_DIRECTORY_FILE, &Dir);
    EXPECT(NT_SUCCESS(Status), "create \\rp = 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    NtfsFixtureClose(&Fix, Dir);

    /* (b) get-when-missing */
    Status = GetReparse(L"\\rp", GetBuf, sizeof(GetBuf), &Returned);
    EXPECT(Status == STATUS_NOT_A_REPARSE_POINT, "get-when-missing = 0x%x", (unsigned)Status);

    /* (a) set + read back */
    SetLength = BuildMountPoint(Set, sizeof(SetBuf));
    Status = ReparseFsctl(L"\\rp", FSCTL_SET_REPARSE_POINT, Set, SetLength);
    EXPECT(NT_SUCCESS(Status), "set-reparse = 0x%x", (unsigned)Status);
    Status = GetReparse(L"\\rp", GetBuf, sizeof(GetBuf), &Returned);
    EXPECT(NT_SUCCESS(Status), "get after set = 0x%x", (unsigned)Status);
    EXPECT(Returned == SetLength, "got %lu bytes (want %u)", (unsigned long)Returned, SetLength);
    EXPECT(Got->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT, "got tag 0x%x", (unsigned)Got->ReparseTag);
    EXPECT(Got->ReparseDataLength == Set->ReparseDataLength && Returned == SetLength &&
           memcmp(GetBuf, SetBuf, SetLength) == 0, "data bytes round-trip");

    Status = Remount();
    EXPECT(NT_SUCCESS(Status), "remount = 0x%x", (unsigned)Status);
    Status = GetReparse(L"\\rp", GetBuf, sizeof(GetBuf), &Returned);
    EXPECT(NT_SUCCESS(Status) && Returned == SetLength && memcmp(GetBuf, SetBuf, SetLength) == 0,
           "reparse point persists (0x%x)", (unsigned)Status);

    /* (c) delete */
    memset(&Del, 0, sizeof(Del));
    Del.ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    Del.ReparseDataLength = 0;
    Status = ReparseFsctl(L"\\rp", FSCTL_DELETE_REPARSE_POINT, &Del, REPARSE_GUID_DATA_BUFFER_HEADER_SIZE);
    EXPECT(NT_SUCCESS(Status), "delete-reparse = 0x%x", (unsigned)Status);
    Status = GetReparse(L"\\rp", GetBuf, sizeof(GetBuf), &Returned);
    EXPECT(Status == STATUS_NOT_A_REPARSE_POINT, "get-after-delete = 0x%x", (unsigned)Status);
}

static NTSTATUS
ObjectIdFsctl(PCWSTR Path, ULONG Code, PVOID In, ULONG InLength, PVOID Out, ULONG OutLength,
              PULONG_PTR Returned)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureOpen(&Fix, Path, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(&Fix, F, Code, In, InLength, Out, OutLength, Returned);
    NtfsFixtureClose(&Fix, F);
    return Status;
}

static void
TestObjectIdRoundTrip(void)
{
    static const UCHAR kOid[16] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
    };
    FILE_OBJECTID_BUFFER Set, Got;
    PFILE_OBJECT F;
    ULONG_PTR Returned;
    NTSTATUS Status;

    Status = NtfsFixtureCreateFile(&Fix, L"\\oid", FILE_NON_DIRECTORY_FILE, &F);
    EXPECT(NT_SUCCESS(Status), "create \\oid = 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    NtfsFixtureClose(&Fix, F);

    /* (b) get-when-missing */
    memset(&Got, 0xA5, sizeof(Got));
    Status = ObjectIdFsctl(L"\\oid", FSCTL_GET_OBJECT_ID, NULL, 0, &Got, sizeof(Got), &Returned);
    EXPECT(Status == STATUS_OBJECTID_NOT_FOUND, "get-when-missing = 0x%x", (unsigned)Status);

    /* (a) set + read back */
    memset(&Set, 0, sizeof(Set));
    memcpy(Set.ObjectId, kOid, sizeof(kOid));
    Status = ObjectIdFsctl(L"\\oid", FSCTL_SET_OBJECT_ID, &Set, sizeof(Set), NULL, 0, NULL);
    EXPECT(NT_SUCCESS(Status), "set-objectid = 0x%x", (unsigned)Status);
    memset(&Got, 0, sizeof(Got));
    Status = ObjectIdFsctl(L"\\oid", FSCTL_GET_OBJECT_ID, NULL, 0, &Got, sizeof(Got), &Returned);
    EXPECT(NT_SUCCESS(Status), "get-objectid = 0x%x", (unsigned)Status);
    EXPECT(Returned == sizeof(Got) && memcmp(Got.ObjectId, kOid, sizeof(kOid)) == 0,
           "object-id bytes round-trip");

    Status = Remount();
    EXPECT(NT_SUCCESS(Status), "remount = 0x%x", (unsigned)Status);
    memset(&Got, 0, sizeof(Got));
    Status = ObjectIdFsctl(L"\\oid", FSCTL_GET_OBJECT_ID, NULL, 0, &Got, sizeof(Got), &Returned);
    EXPECT(NT_SUCCESS(Status) && memcmp(Got.ObjectId, kOid, sizeof(kOid)) == 0,
           "object id persists (0x%x)", (unsigned)Status);

    /* (c) delete */
    Status = ObjectIdFsctl(L"\\oid", FSCTL_DELETE_OBJECT_ID, NULL, 0, NULL, 0, NULL);
    EXPECT(NT_SUCCESS(Status), "delete-objectid = 0x%x", (unsigned)Status);
    Status = ObjectIdFsctl(L"\\oid", FSCTL_GET_OBJECT_ID, NULL, 0, &Got, sizeof(Got), &Returned);
    EXPECT(Status == STATUS_OBJECTID_NOT_FOUND, "get-after-delete = 0x%x", (unsigned)Status);
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_ntfs_metadata_roundtrip.img";
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 64ULL << 20, 512, 4096, NULL) != 0)
        return 2;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not mount the formatted volume (0x%x)\n", (unsigned)Status);
        return 1;
    }

    TestReparseRoundTrip();
    TestObjectIdRoundTrip();

    Status = NtfsFixtureDismount(&Fix);
    EXPECT(NT_SUCCESS(Status), "dismount = 0x%x", (unsigned)Status);
    EXPECT(NtfsFixtureCheck(&Fix, "after round trips") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);

    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: reparse-point and object-id round-trips\n");
    return 0;
}
