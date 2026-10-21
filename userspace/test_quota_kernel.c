/*
 * Quota entries through the driver's quota requests.
 *
 * Formats a volume with ntfslib's NtfsFormat (its \$Extend\$Quota carries the
 * default limits and the Administrators owner), mounts it with the driver,
 * and drives IRP_MJ_SET_QUOTA / IRP_MJ_QUERY_QUOTA on a volume handle
 * (MS-FSA 2.1.5.20/2.1.5.21) through a full set / get / enumerate / update /
 * delete cycle:
 *
 *  - a SID without an entry reads back as an entry with zero limits;
 *  - set System and Users limits; each reads back its own threshold/limit;
 *  - an enumeration from a restarted scan lists exactly Administrators
 *    (the formatter's), System and Users, then STATUS_NO_MORE_ENTRIES;
 *  - an update of System changes its limit;
 *  - deleting Users (QuotaLimit -2) removes it: it reads back as zero
 *    limits and leaves the enumeration; deleting it again is
 *    STATUS_NO_MATCH;
 *  - the builtin Administrators keep no finite limit (STATUS_ACCESS_DENIED);
 *  - the entries survive a dismount and remount, and the volume stays
 *    consistent for ntfslib's checker;
 *  - a volume whose $Extend has no $Quota refuses quota requests
 *    (STATUS_INVALID_DEVICE_REQUEST).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

static int g_fail = 0;
#define EXPECT(cond, msg, ...) do {                                      \
    if (!(cond)) {                                                       \
        fprintf(stderr, "FAIL[%s]: " msg "\n", __func__, ##__VA_ARGS__); \
        g_fail++;                                                        \
    }                                                                    \
} while (0)

/* S-1-5-18 (LocalSystem) */
static const UCHAR kSidSystem[] = {
    0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
    0x12, 0x00, 0x00, 0x00
};
/* S-1-5-32-544 (Administrators) */
static const UCHAR kSidAdmins[] = {
    0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
    0x20, 0x00, 0x00, 0x00,
    0x20, 0x02, 0x00, 0x00
};
/* S-1-5-32-545 (Users) */
static const UCHAR kSidUsers[] = {
    0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
    0x20, 0x00, 0x00, 0x00,
    0x21, 0x02, 0x00, 0x00
};

static NTFS_FIXTURE Fix;
static PFILE_OBJECT Volume;

static NTSTATUS
SetQuota(const UCHAR *Sid, ULONG SidLength, LONGLONG Threshold, LONGLONG Limit)
{
    ULONG Size = FIELD_OFFSET(FILE_QUOTA_INFORMATION, Sid) + SidLength;
    PFILE_QUOTA_INFORMATION Q = calloc(1, Size);
    NTSTATUS Status;

    Q->NextEntryOffset = 0;
    Q->SidLength = SidLength;
    Q->QuotaThreshold.QuadPart = Threshold;
    Q->QuotaLimit.QuadPart = Limit;
    memcpy(&Q->Sid, Sid, SidLength);
    Status = NtfsFixtureSetQuota(&Fix, Volume, Q, Size);
    free(Q);
    return Status;
}

/* Query by SID list of one. */
static NTSTATUS
GetQuota(const UCHAR *Sid, ULONG SidLength, PFILE_QUOTA_INFORMATION Out, ULONG OutLength)
{
    ULONG Size = FIELD_OFFSET(FILE_GET_QUOTA_INFORMATION, Sid) + SidLength;
    PFILE_GET_QUOTA_INFORMATION G = calloc(1, Size);
    ULONG_PTR Returned = 0;
    NTSTATUS Status;

    G->NextEntryOffset = 0;
    G->SidLength = SidLength;
    memcpy(&G->Sid, Sid, SidLength);
    memset(Out, 0xCC, OutLength);
    Status = NtfsFixtureQueryQuota(&Fix, Volume, Out, OutLength, G, Size, NULL, TRUE, FALSE,
                                   &Returned);
    free(G);
    if (NT_SUCCESS(Status) &&
        (Returned < FIELD_OFFSET(FILE_QUOTA_INFORMATION, Sid) + SidLength ||
         Out->SidLength != SidLength || memcmp(&Out->Sid, Sid, SidLength) != 0))
        return STATUS_DATA_ERROR;
    return Status;
}

/* Enumerate everything from a restarted scan: which of the three SIDs it
 * lists (bit 0 System, 1 Admins, 2 Users), how many entries in total. */
static NTSTATUS
Enumerate(PULONG Seen, PULONG Count)
{
    UCHAR Buffer[1024];
    BOOLEAN Restart = TRUE;
    ULONG_PTR Returned;
    NTSTATUS Status;

    *Seen = 0;
    *Count = 0;
    for (;;)
    {
        PFILE_QUOTA_INFORMATION Q = (PVOID)Buffer;

        Status = NtfsFixtureQueryQuota(&Fix, Volume, Buffer, sizeof(Buffer), NULL, 0, NULL,
                                       Restart, FALSE, &Returned);
        Restart = FALSE;
        if (Status == STATUS_NO_MORE_ENTRIES)
            return STATUS_SUCCESS;
        if (!NT_SUCCESS(Status))
            return Status;
        for (;;)
        {
            (*Count)++;
            if (Q->SidLength == sizeof(kSidSystem) && !memcmp(&Q->Sid, kSidSystem, sizeof(kSidSystem)))
                *Seen |= 1;
            else if (Q->SidLength == sizeof(kSidAdmins) && !memcmp(&Q->Sid, kSidAdmins, sizeof(kSidAdmins)))
                *Seen |= 2;
            else if (Q->SidLength == sizeof(kSidUsers) && !memcmp(&Q->Sid, kSidUsers, sizeof(kSidUsers)))
                *Seen |= 4;
            if (Q->NextEntryOffset == 0)
                break;
            Q = (PVOID)((PUCHAR)Q + Q->NextEntryOffset);
        }
    }
}

static void
TestQuotaCycle(void)
{
    UCHAR Buf[256];
    PFILE_QUOTA_INFORMATION Got = (PVOID)Buf;
    ULONG Seen, Count;
    NTSTATUS Status;

    /* No entry yet: zero limits. */
    Status = GetQuota(kSidSystem, sizeof(kSidSystem), Got, sizeof(Buf));
    EXPECT(NT_SUCCESS(Status), "empty get = 0x%x", (unsigned)Status);
    EXPECT(Got->QuotaLimit.QuadPart == 0 && Got->QuotaThreshold.QuadPart == 0 &&
           Got->QuotaUsed.QuadPart == 0, "empty get is zero limits");

    Status = SetQuota(kSidSystem, sizeof(kSidSystem), 0x100000, 0x200000);
    EXPECT(NT_SUCCESS(Status), "set System = 0x%x", (unsigned)Status);
    Status = SetQuota(kSidUsers, sizeof(kSidUsers), 0x300000, 0x400000);
    EXPECT(NT_SUCCESS(Status), "set Users = 0x%x", (unsigned)Status);

    Status = GetQuota(kSidSystem, sizeof(kSidSystem), Got, sizeof(Buf));
    EXPECT(NT_SUCCESS(Status), "get System = 0x%x", (unsigned)Status);
    EXPECT(Got->QuotaThreshold.QuadPart == 0x100000, "System threshold round-trip");
    EXPECT(Got->QuotaLimit.QuadPart == 0x200000, "System limit round-trip");
    Status = GetQuota(kSidUsers, sizeof(kSidUsers), Got, sizeof(Buf));
    EXPECT(NT_SUCCESS(Status), "get Users = 0x%x", (unsigned)Status);
    EXPECT(Got->QuotaThreshold.QuadPart == 0x300000 && Got->QuotaLimit.QuadPart == 0x400000,
           "Users limits round-trip");

    Status = Enumerate(&Seen, &Count);
    EXPECT(NT_SUCCESS(Status), "enumerate = 0x%x", (unsigned)Status);
    EXPECT(Seen == 7 && Count == 3, "enumeration lists Admins, System, Users (seen %x count %u)",
           Seen, Count);

    /* Update in place. */
    Status = SetQuota(kSidSystem, sizeof(kSidSystem), 0x100000, 0x280000);
    EXPECT(NT_SUCCESS(Status), "update System = 0x%x", (unsigned)Status);
    Status = GetQuota(kSidSystem, sizeof(kSidSystem), Got, sizeof(Buf));
    EXPECT(NT_SUCCESS(Status) && Got->QuotaLimit.QuadPart == 0x280000, "System updated limit");
    Status = Enumerate(&Seen, &Count);
    EXPECT(NT_SUCCESS(Status) && Seen == 7 && Count == 3, "update adds no entry (count %u)", Count);

    /* Delete. */
    Status = SetQuota(kSidUsers, sizeof(kSidUsers), 0, -2);
    EXPECT(NT_SUCCESS(Status), "delete Users = 0x%x", (unsigned)Status);
    Status = GetQuota(kSidUsers, sizeof(kSidUsers), Got, sizeof(Buf));
    EXPECT(NT_SUCCESS(Status) && Got->QuotaLimit.QuadPart == 0 && Got->QuotaThreshold.QuadPart == 0,
           "Users gone (reads as zero limits)");
    Status = GetQuota(kSidSystem, sizeof(kSidSystem), Got, sizeof(Buf));
    EXPECT(NT_SUCCESS(Status) && Got->QuotaLimit.QuadPart == 0x280000, "System survives");
    Status = Enumerate(&Seen, &Count);
    EXPECT(NT_SUCCESS(Status) && Seen == 3 && Count == 2, "Users left the enumeration (seen %x)", Seen);
    Status = SetQuota(kSidUsers, sizeof(kSidUsers), 0, -2);
    EXPECT(Status == STATUS_NO_MATCH, "double-delete = 0x%x", (unsigned)Status);

    /* The builtin Administrators keep no finite limit. */
    Status = SetQuota(kSidAdmins, sizeof(kSidAdmins), 0x1000, 0x2000);
    EXPECT(Status == STATUS_ACCESS_DENIED, "finite Admins limit = 0x%x", (unsigned)Status);
}

/* Renames $Extend's index entry for $Quota (in its resident $INDEX_ROOT) to
 * $Quotb, the shape of a volume without quota support. */
static NTSTATUS
HideQuotaFile(void)
{
    PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    ULONG Offset = 0;
    NTSTATUS Status;

    Status = ReadFileRecord(Fix.Vcb, NTFS_FILE_EXTEND, Rec);
    if (NT_SUCCESS(Status))
        Status = FindAttribute(Fix.Vcb, Rec, AttributeIndexRoot, L"$I30", 4, &Ctx, &Offset);
    if (NT_SUCCESS(Status))
    {
        PNTFS_ATTR_RECORD A = (PVOID)((PUCHAR)Rec + Offset);
        PUCHAR V = (PUCHAR)A + A->Resident.ValueOffset;
        ULONG i, Found = 0;

        Status = STATUS_OBJECT_NAME_NOT_FOUND;
        for (i = 0; i + 12 <= A->Resident.ValueLength; i += 2)
        {
            if (!memcmp(V + i, L"$Quota", 12))
            {
                ((PWCHAR)(V + i))[5] = L'b';   /* $Quotb: no case-insensitive match */
                Found++;
            }
        }
        if (Found == 1)
            Status = UpdateFileRecord(Fix.Vcb, NTFS_FILE_EXTEND, Rec);
        ReleaseAttributeContext(Ctx);
    }
    free(Rec);
    return Status;
}

static NTSTATUS
MountAndOpen(void)
{
    NTSTATUS Status = NtfsFixtureMount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreate(&Fix, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                                   0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT, &Volume, NULL);
    return Status;
}

static NTSTATUS
CloseAndDismount(void)
{
    NtfsFixtureClose(&Fix, Volume);
    Volume = NULL;
    return NtfsFixtureDismount(&Fix);
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_quota_kernel.img";
    UCHAR Buf[256];
    PFILE_QUOTA_INFORMATION Got = (PVOID)Buf;
    ULONG Seen, Count;
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 64ULL << 20, 512, 4096, NULL) != 0)
        return 2;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = MountAndOpen();
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "mount/open failed: 0x%x\n", (unsigned)Status);
        return 2;
    }

    TestQuotaCycle();

    Status = CloseAndDismount();
    EXPECT(NT_SUCCESS(Status), "dismount = 0x%x", (unsigned)Status);
    EXPECT(NtfsFixtureCheck(&Fix, "after quota cycle") == 0, "volume consistent");

    /* Persistence. */
    Status = MountAndOpen();
    EXPECT(NT_SUCCESS(Status), "remount = 0x%x", (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        Status = GetQuota(kSidSystem, sizeof(kSidSystem), Got, sizeof(Buf));
        EXPECT(NT_SUCCESS(Status) && Got->QuotaLimit.QuadPart == 0x280000 &&
               Got->QuotaThreshold.QuadPart == 0x100000, "System limits persist");
        Status = Enumerate(&Seen, &Count);
        EXPECT(NT_SUCCESS(Status) && Seen == 3 && Count == 2, "entries persist (seen %x count %u)",
               Seen, Count);

        /* A volume without $Quota. */
        Status = HideQuotaFile();
        EXPECT(NT_SUCCESS(Status), "hide $Quota = 0x%x", (unsigned)Status);
        Status = CloseAndDismount();
        EXPECT(NT_SUCCESS(Status), "dismount = 0x%x", (unsigned)Status);
        Status = MountAndOpen();
        EXPECT(NT_SUCCESS(Status), "remount without $Quota = 0x%x", (unsigned)Status);
        if (NT_SUCCESS(Status))
        {
            EXPECT(Fix.Vcb->QuotaMftIndex == 0, "no quota file found");
            Status = SetQuota(kSidSystem, sizeof(kSidSystem), 0x100000, 0x200000);
            EXPECT(Status == STATUS_INVALID_DEVICE_REQUEST, "absent-quota set = 0x%x", (unsigned)Status);
            CloseAndDismount();
        }
    }
    NtfsFixtureDetach(&Fix);

    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: quota set/get/enumerate/update/delete through IRP_MJ_SET/QUERY_QUOTA\n");
    return 0;
}
