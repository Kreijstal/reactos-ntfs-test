/*
 * Fixture for test_ntfs_metadata_features.c: every metadata kind is set and
 * read through the request a program would use, on a volume formatted by
 * ntfslib's NtfsFormat and mounted by the driver (ntfs_fixture):
 *   security    IRP_MJ_SET_SECURITY / IRP_MJ_QUERY_SECURITY (owner)
 *   EA          IRP_MJ_SET_EA / IRP_MJ_QUERY_EA by name
 *   reparse     FSCTL_SET_REPARSE_POINT / FSCTL_GET_REPARSE_POINT
 *   object ID   FSCTL_SET_OBJECT_ID / FSCTL_GET_OBJECT_ID
 *   quota       IRP_MJ_SET_QUOTA / IRP_MJ_QUERY_QUOTA for the SID
 *               S-1-5-21-1-2-3-<SidKey>
 * Each value is read back after a dismount and remount, so the round trip
 * is through the disk, and the volume must stay consistent for ntfslib's
 * checker.
 */
#include <stdio.h>
#include <string.h>

#include "ntfs_fixture.h"

typedef struct _TEST_META_ENV
{
    NTFS_FIXTURE Fix;
    PFILE_OBJECT Volume;
    ULONGLONG FileRef;
} TEST_META_ENV;

static WCHAR g_Path[64];

static NTSTATUS
OpenVolume(TEST_META_ENV *Env)
{
    return NtfsFixtureCreate(&Env->Fix, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT,
                             &Env->Volume, NULL);
}

/* Dismount and mount again: what is read next comes from the disk. */
static NTSTATUS
Remount(TEST_META_ENV *Env)
{
    NTSTATUS Status;

    NtfsFixtureClose(&Env->Fix, Env->Volume);
    Env->Volume = NULL;
    Status = NtfsFixtureDismount(&Env->Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Env->Fix);
    if (NT_SUCCESS(Status))
        Status = OpenVolume(Env);
    return Status;
}

/* The file itself, not what a reparse point on it names: once the reparse
 * test has tagged it, a plain open returns STATUS_REPARSE. */
static NTSTATUS
OpenFile(TEST_META_ENV *Env, ACCESS_MASK Access, ULONG Options, PFILE_OBJECT *F)
{
    NTSTATUS Status = NtfsFixtureCreate(&Env->Fix, NULL, g_Path, Access | SYNCHRONIZE, 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                        Options | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT,
                                        F, NULL);
    return Status == STATUS_REPARSE ? STATUS_UNSUCCESSFUL : Status;
}

NTSTATUS
TestMetaInitFixture(const char *ImagePath, TEST_META_ENV *Env)
{
    NTSTATUS Status;

    if (NtfsFixtureFormat(ImagePath, 64ULL << 20, 512, 4096, NULL) != 0)
        return STATUS_UNSUCCESSFUL;
    Status = NtfsFixtureAttach(&Env->Fix, ImagePath, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Env->Fix);
    if (NT_SUCCESS(Status))
        Status = OpenVolume(Env);
    return Status;
}

NTSTATUS
TestMetaCreateFile(TEST_META_ENV *Env, const WCHAR *Name, ULONGLONG *FileRefOut)
{
    FILE_INTERNAL_INFORMATION Internal;
    PFILE_OBJECT F;
    NTSTATUS Status;
    size_t n = 1;

    g_Path[0] = L'\\';
    while (*Name && n < 63)
        g_Path[n++] = *Name++;
    g_Path[n] = 0;
    Status = NtfsFixtureCreateFile(&Env->Fix, g_Path, FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureQueryInformation(&Env->Fix, F, FileInternalInformation, &Internal, sizeof(Internal), NULL);
    if (NT_SUCCESS(Status))
        *FileRefOut = (ULONGLONG)Internal.IndexNumber.QuadPart;
    NtfsFixtureClose(&Env->Fix, F);
    return Status;
}

NTSTATUS
TestMetaSetSecurity(TEST_META_ENV *Env, ULONGLONG FileRef, const void *SecurityDescriptor, ULONG Length)
{
    PFILE_OBJECT F;
    NTSTATUS Status;

    (void)FileRef; (void)Length;
    Status = OpenFile(Env, WRITE_OWNER, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureSetSecurity(&Env->Fix, F, OWNER_SECURITY_INFORMATION, (PSECURITY_DESCRIPTOR)SecurityDescriptor);
    NtfsFixtureClose(&Env->Fix, F);
    return NT_SUCCESS(Status) ? Remount(Env) : Status;
}

NTSTATUS
TestMetaGetSecurity(TEST_META_ENV *Env, ULONGLONG FileRef, void *Buffer, ULONG BufferLength, ULONG *LengthOut)
{
    PFILE_OBJECT F;
    ULONG_PTR Returned = 0;
    NTSTATUS Status;

    (void)FileRef;
    Status = OpenFile(Env, READ_CONTROL, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureQuerySecurity(&Env->Fix, F, OWNER_SECURITY_INFORMATION, Buffer, BufferLength, &Returned);
    NtfsFixtureClose(&Env->Fix, F);
    *LengthOut = (ULONG)Returned;
    return Status;
}

NTSTATUS
TestMetaSetEa(TEST_META_ENV *Env, ULONGLONG FileRef, const char *EaName, const void *Value, ULONG ValueLength)
{
    UCHAR Buf[256];
    PFILE_FULL_EA_INFORMATION Ea = (PVOID)Buf;
    ULONG NameLength = (ULONG)strlen(EaName);
    PFILE_OBJECT F;
    NTSTATUS Status;

    (void)FileRef;
    memset(Buf, 0, sizeof(Buf));
    Ea->NextEntryOffset = 0;
    Ea->Flags = 0;
    Ea->EaNameLength = (UCHAR)NameLength;
    Ea->EaValueLength = (USHORT)ValueLength;
    memcpy(Ea->EaName, EaName, NameLength + 1);
    memcpy(Ea->EaName + NameLength + 1, Value, ValueLength);
    Status = OpenFile(Env, FILE_WRITE_EA, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureSetEa(&Env->Fix, F, Ea, FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName) + NameLength + 1 +
                                                ValueLength);
    NtfsFixtureClose(&Env->Fix, F);
    return NT_SUCCESS(Status) ? Remount(Env) : Status;
}

NTSTATUS
TestMetaGetEa(TEST_META_ENV *Env, ULONGLONG FileRef, const char *EaName, void *Buffer, ULONG BufferLength,
              ULONG *LengthOut)
{
    UCHAR List[128], Out[512];
    PFILE_GET_EA_INFORMATION Get = (PVOID)List;
    PFILE_FULL_EA_INFORMATION Ea = (PVOID)Out;
    ULONG NameLength = (ULONG)strlen(EaName);
    PFILE_OBJECT F;
    NTSTATUS Status;

    (void)FileRef;
    memset(List, 0, sizeof(List));
    Get->NextEntryOffset = 0;
    Get->EaNameLength = (UCHAR)NameLength;
    memcpy(Get->EaName, EaName, NameLength + 1);
    Status = OpenFile(Env, FILE_READ_EA, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureQueryEa(&Env->Fix, F, Out, sizeof(Out), Get,
                                FIELD_OFFSET(FILE_GET_EA_INFORMATION, EaName) + NameLength + 1, TRUE, NULL);
    NtfsFixtureClose(&Env->Fix, F);
    if (!NT_SUCCESS(Status))
        return Status;
    /* NTFS keeps EA names upper-cased; the lookup is case-insensitive. */
    if (Ea->EaNameLength != NameLength || strncasecmp(Ea->EaName, EaName, NameLength) != 0 ||
        Ea->EaValueLength > BufferLength)
        return STATUS_DATA_ERROR;
    memcpy(Buffer, Ea->EaName + NameLength + 1, Ea->EaValueLength);
    *LengthOut = Ea->EaValueLength;
    return STATUS_SUCCESS;
}

NTSTATUS
TestMetaSetReparse(TEST_META_ENV *Env, ULONGLONG FileRef, ULONG Tag, const void *Data, ULONG DataLength)
{
    UCHAR Buf[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    PREPARSE_DATA_BUFFER R = (PVOID)Buf;
    PFILE_OBJECT F;
    NTSTATUS Status;

    (void)FileRef;
    R->ReparseTag = Tag;
    R->ReparseDataLength = (USHORT)DataLength;
    R->Reserved = 0;
    memcpy(R->GenericReparseBuffer.DataBuffer, Data, DataLength);
    Status = OpenFile(Env, FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA, FILE_OPEN_REPARSE_POINT, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(&Env->Fix, F, FSCTL_SET_REPARSE_POINT, R, REPARSE_DATA_BUFFER_HEADER_SIZE + DataLength,
                              NULL, 0, NULL);
    NtfsFixtureClose(&Env->Fix, F);
    return NT_SUCCESS(Status) ? Remount(Env) : Status;
}

NTSTATUS
TestMetaGetReparse(TEST_META_ENV *Env, ULONGLONG FileRef, ULONG *TagOut, void *Buffer, ULONG BufferLength,
                   ULONG *LengthOut)
{
    UCHAR Buf[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    PREPARSE_DATA_BUFFER R = (PVOID)Buf;
    PFILE_OBJECT F;
    ULONG_PTR Returned = 0;
    NTSTATUS Status;

    (void)FileRef;
    Status = OpenFile(Env, FILE_READ_ATTRIBUTES, FILE_OPEN_REPARSE_POINT, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(&Env->Fix, F, FSCTL_GET_REPARSE_POINT, NULL, 0, Buf, sizeof(Buf), &Returned);
    NtfsFixtureClose(&Env->Fix, F);
    if (!NT_SUCCESS(Status))
        return Status;
    if (Returned != REPARSE_DATA_BUFFER_HEADER_SIZE + R->ReparseDataLength || R->ReparseDataLength > BufferLength)
        return STATUS_DATA_ERROR;
    *TagOut = R->ReparseTag;
    memcpy(Buffer, R->GenericReparseBuffer.DataBuffer, R->ReparseDataLength);
    *LengthOut = R->ReparseDataLength;
    return STATUS_SUCCESS;
}

NTSTATUS
TestMetaSetObjectId(TEST_META_ENV *Env, ULONGLONG FileRef, const UCHAR ObjectId[16])
{
    FILE_OBJECTID_BUFFER Set;
    PFILE_OBJECT F;
    NTSTATUS Status;

    (void)FileRef;
    memset(&Set, 0, sizeof(Set));
    memcpy(Set.ObjectId, ObjectId, 16);
    Status = OpenFile(Env, FILE_WRITE_DATA, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(&Env->Fix, F, FSCTL_SET_OBJECT_ID, &Set, sizeof(Set), NULL, 0, NULL);
    NtfsFixtureClose(&Env->Fix, F);
    return NT_SUCCESS(Status) ? Remount(Env) : Status;
}

NTSTATUS
TestMetaGetObjectId(TEST_META_ENV *Env, ULONGLONG FileRef, UCHAR ObjectId[16])
{
    FILE_OBJECTID_BUFFER Got;
    PFILE_OBJECT F;
    NTSTATUS Status;

    (void)FileRef;
    Status = OpenFile(Env, FILE_READ_ATTRIBUTES, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(&Env->Fix, F, FSCTL_GET_OBJECT_ID, NULL, 0, &Got, sizeof(Got), NULL);
    NtfsFixtureClose(&Env->Fix, F);
    if (NT_SUCCESS(Status))
        memcpy(ObjectId, Got.ObjectId, 16);
    return Status;
}

/* S-1-5-21-1-2-3-<SidKey> */
static ULONG
BuildSid(PUCHAR Sid, ULONGLONG SidKey)
{
    static const UCHAR Prefix[] = { 1, 5, 0, 0, 0, 0, 0, 5 };
    ULONG Sub[5] = { 21, 1, 2, 3, (ULONG)SidKey };

    memcpy(Sid, Prefix, sizeof(Prefix));
    memcpy(Sid + 8, Sub, sizeof(Sub));
    return 8 + sizeof(Sub);
}

NTSTATUS
TestMetaSetQuota(TEST_META_ENV *Env, ULONGLONG SidKey, ULONGLONG Limit, ULONGLONG Threshold)
{
    UCHAR Buf[128];
    PFILE_QUOTA_INFORMATION Q = (PVOID)Buf;
    ULONG SidLength;
    NTSTATUS Status;

    memset(Buf, 0, sizeof(Buf));
    SidLength = BuildSid((PUCHAR)&Q->Sid, SidKey);
    Q->SidLength = SidLength;
    Q->QuotaLimit.QuadPart = (LONGLONG)Limit;
    Q->QuotaThreshold.QuadPart = (LONGLONG)Threshold;
    Status = NtfsFixtureSetQuota(&Env->Fix, Env->Volume, Q, FIELD_OFFSET(FILE_QUOTA_INFORMATION, Sid) + SidLength);
    return NT_SUCCESS(Status) ? Remount(Env) : Status;
}

NTSTATUS
TestMetaGetQuota(TEST_META_ENV *Env, ULONGLONG SidKey, ULONGLONG *LimitOut, ULONGLONG *ThresholdOut)
{
    UCHAR List[128], Out[256];
    PFILE_GET_QUOTA_INFORMATION Get = (PVOID)List;
    PFILE_QUOTA_INFORMATION Q = (PVOID)Out;
    ULONG SidLength;
    NTSTATUS Status;

    memset(List, 0, sizeof(List));
    SidLength = BuildSid((PUCHAR)&Get->Sid, SidKey);
    Get->SidLength = SidLength;
    Status = NtfsFixtureQueryQuota(&Env->Fix, Env->Volume, Out, sizeof(Out), Get,
                                   FIELD_OFFSET(FILE_GET_QUOTA_INFORMATION, Sid) + SidLength, NULL, TRUE, FALSE, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    *LimitOut = (ULONGLONG)Q->QuotaLimit.QuadPart;
    *ThresholdOut = (ULONGLONG)Q->QuotaThreshold.QuadPart;
    return STATUS_SUCCESS;
}

VOID
TestMetaTeardown(TEST_META_ENV *Env, int *rc)
{
    if (Env->Volume != NULL)
        NtfsFixtureClose(&Env->Fix, Env->Volume);
    if (Env->Fix.Vcb != NULL && !NT_SUCCESS(NtfsFixtureDismount(&Env->Fix)))
        *rc = 1;
    if (*rc == 0 && NtfsFixtureCheck(&Env->Fix, "after metadata features") != 0)
    {
        fprintf(stderr, "FAIL: volume inconsistent after metadata features\n");
        *rc = 1;
    }
    NtfsFixtureDetach(&Env->Fix);
}
