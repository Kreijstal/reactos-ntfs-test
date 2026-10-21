/*
 * SID-collated view index (shape of $Quota:$O).
 *
 * Formats a volume with ntfslib's NtfsFormat, which creates
 * \$Extend\$Quota with a COLLATION_NTOFS_SID $O index holding one owner
 * (Administrators -> owner ID 0x100), mounts it with the driver and drives
 * the driver's view-index operations -- the ones quotas.c uses to map SIDs
 * to owner IDs -- on that index:
 *
 *  - CompareTreeKeys(COLLATION_NTOFS_SID) orders System < Admins < Users;
 *  - the formatter's Administrators entry is found by SID with its owner ID;
 *  - out-of-order inserts of System and Users come back in collation order
 *    (System, Admins, Users), and each SID looks up its own owner ID;
 *  - removing the middle SID leaves the others findable.
 * The formatter's entry is restored at the end and the volume must stay
 * consistent for ntfslib's checker.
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
static ULONGLONG QuotaMft;

static LONG
CompareSidKeys(const UCHAR *A, ULONG ALen, const UCHAR *B, ULONG BLen)
{
    PINDEX_ENTRY_ATTRIBUTE Ea = NtfsAllocateViewIndexEntry((PVOID)A, (USHORT)ALen, NULL, 0);
    PINDEX_ENTRY_ATTRIBUTE Eb = NtfsAllocateViewIndexEntry((PVOID)B, (USHORT)BLen, NULL, 0);
    B_TREE_KEY Ka, Kb, End;
    LONG Cmp;

    memset(&Ka, 0, sizeof(Ka));
    memset(&Kb, 0, sizeof(Kb));
    memset(&End, 0, sizeof(End));
    Ka.IndexEntry = Ea; Ka.NextKey = &End;
    Kb.IndexEntry = Eb; Kb.NextKey = &End;
    Cmp = CompareTreeKeys(&Ka, &Kb, COLLATION_NTOFS_SID, FALSE);
    ExFreePoolWithTag(Ea, TAG_NTFS);
    ExFreePoolWithTag(Eb, TAG_NTFS);
    return Cmp;
}

static void
TestSidCollation(void)
{
    LONG cmp;

    cmp = CompareSidKeys(kSidSystem, sizeof(kSidSystem), kSidSystem, sizeof(kSidSystem));
    EXPECT(cmp == 0, "System == System -> %ld", (long)cmp);
    /* System (1 subauthority) < Admins (2 subauthorities) */
    cmp = CompareSidKeys(kSidSystem, sizeof(kSidSystem), kSidAdmins, sizeof(kSidAdmins));
    EXPECT(cmp < 0, "System < Admins -> %ld", (long)cmp);
    /* Admins (544) < Users (545): the last subauthority differs */
    cmp = CompareSidKeys(kSidAdmins, sizeof(kSidAdmins), kSidUsers, sizeof(kSidUsers));
    EXPECT(cmp < 0, "Admins < Users -> %ld", (long)cmp);
    cmp = CompareSidKeys(kSidUsers, sizeof(kSidUsers), kSidAdmins, sizeof(kSidAdmins));
    EXPECT(cmp > 0, "Users > Admins -> %ld", (long)cmp);
}

static NTSTATUS
Insert(const UCHAR *Sid, ULONG SidLen, ULONG Owner)
{
    PINDEX_ENTRY_ATTRIBUTE E = NtfsAllocateViewIndexEntry((PVOID)Sid, (USHORT)SidLen, &Owner, sizeof(Owner));
    NTSTATUS Status = NtfsInsertIndexEntry(Fix.Vcb, QuotaMft, L"$O", 2, E, FALSE);
    ExFreePoolWithTag(E, TAG_NTFS);
    return Status;
}

static NTSTATUS
Remove(const UCHAR *Sid, ULONG SidLen)
{
    PINDEX_ENTRY_ATTRIBUTE E = NtfsAllocateViewIndexEntry((PVOID)Sid, (USHORT)SidLen, NULL, 0);
    NTSTATUS Status = NtfsRemoveIndexEntry(Fix.Vcb, QuotaMft, L"$O", 2, E, FALSE);
    ExFreePoolWithTag(E, TAG_NTFS);
    return Status;
}

static NTSTATUS
Find(const UCHAR *Sid, ULONG SidLen, PULONG Owner)
{
    PINDEX_ENTRY_ATTRIBUTE S = NtfsAllocateViewIndexEntry((PVOID)Sid, (USHORT)SidLen, NULL, 0);
    PINDEX_ENTRY_ATTRIBUTE F = NULL;
    NTSTATUS Status = NtfsFindIndexEntry(Fix.Vcb, QuotaMft, L"$O", 2, S, &F);

    ExFreePoolWithTag(S, TAG_NTFS);
    *Owner = 0;
    if (NT_SUCCESS(Status) && F != NULL)
    {
        if (F->Data.ViewIndex.DataLength == sizeof(ULONG))
            memcpy(Owner, (PUCHAR)F + F->Data.ViewIndex.DataOffset, sizeof(ULONG));
        else
            Status = STATUS_FILE_CORRUPT_ERROR;
        ExFreePoolWithTag(F, TAG_NTFS);
    }
    return Status;
}

typedef struct _ORDER
{
    ULONG Count;
    BOOLEAN Ok;
} ORDER;

static BOOLEAN
OrderVisitor(PINDEX_ENTRY_ATTRIBUTE Entry, PVOID Context)
{
    static const UCHAR *Expected[3] = { kSidSystem, kSidAdmins, kSidUsers };
    static const ULONG ExpectedLen[3] = { sizeof(kSidSystem), sizeof(kSidAdmins), sizeof(kSidUsers) };
    ORDER *O = Context;

    if (O->Count >= 3 || Entry->KeyLength != ExpectedLen[O->Count] ||
        memcmp(&Entry->FileName, Expected[O->Count], ExpectedLen[O->Count]) != 0)
        O->Ok = FALSE;
    O->Count++;
    return TRUE;
}

static void
TestSidIndex(void)
{
    ULONG OwnerSys = 0x101, OwnerUsr = 0x102, Got = 0;
    NTSTATUS Status;
    ORDER O;

    /* The formatter's owner for Administrators. */
    Status = Find(kSidAdmins, sizeof(kSidAdmins), &Got);
    EXPECT(NT_SUCCESS(Status) && Got == 0x100, "formatter's Admins -> 0x%x (0x%x)", Got, (unsigned)Status);

    Status = Insert(kSidUsers, sizeof(kSidUsers), OwnerUsr);
    EXPECT(NT_SUCCESS(Status), "insert Users = 0x%x", (unsigned)Status);
    Status = Insert(kSidSystem, sizeof(kSidSystem), OwnerSys);
    EXPECT(NT_SUCCESS(Status), "insert System = 0x%x", (unsigned)Status);
    Status = Insert(kSidAdmins, sizeof(kSidAdmins), 0x103);
    EXPECT(Status == STATUS_OBJECT_NAME_COLLISION, "duplicate Admins = 0x%x", (unsigned)Status);

    O.Count = 0;
    O.Ok = TRUE;
    {
        /* Inclusive bounds below and above every SID: binary collation. */
        UCHAR LowKey[1] = { 0x00 }, HighKey[68];
        PINDEX_ENTRY_ATTRIBUTE Low, High;
        memset(HighKey, 0xFF, sizeof(HighKey));
        Low = NtfsAllocateViewIndexEntry(LowKey, sizeof(LowKey), NULL, 0);
        High = NtfsAllocateViewIndexEntry(HighKey, sizeof(HighKey), NULL, 0);
        Status = NtfsVisitIndexEntries(Fix.Vcb, QuotaMft, L"$O", 2, Low, High, OrderVisitor, &O);
        ExFreePoolWithTag(Low, TAG_NTFS);
        ExFreePoolWithTag(High, TAG_NTFS);
    }
    EXPECT(NT_SUCCESS(Status), "walk = 0x%x", (unsigned)Status);
    EXPECT(O.Count == 3, "have 3 keys (got %u)", O.Count);
    EXPECT(O.Ok, "keys are in SID-collation order");

    Status = Find(kSidSystem, sizeof(kSidSystem), &Got);
    EXPECT(NT_SUCCESS(Status) && Got == OwnerSys, "System owner = 0x%x (want 0x%x)", Got, OwnerSys);
    Status = Find(kSidAdmins, sizeof(kSidAdmins), &Got);
    EXPECT(NT_SUCCESS(Status) && Got == 0x100, "Admins owner = 0x%x", Got);
    Status = Find(kSidUsers, sizeof(kSidUsers), &Got);
    EXPECT(NT_SUCCESS(Status) && Got == OwnerUsr, "Users owner = 0x%x", Got);

    /* Remove the middle one, the others survive. */
    Status = Remove(kSidAdmins, sizeof(kSidAdmins));
    EXPECT(NT_SUCCESS(Status), "remove Admins = 0x%x", (unsigned)Status);
    Status = Find(kSidAdmins, sizeof(kSidAdmins), &Got);
    EXPECT(Status == STATUS_OBJECT_NAME_NOT_FOUND, "Admins gone (0x%x)", (unsigned)Status);
    Status = Find(kSidSystem, sizeof(kSidSystem), &Got);
    EXPECT(NT_SUCCESS(Status) && Got == OwnerSys, "System survives");
    Status = Find(kSidUsers, sizeof(kSidUsers), &Got);
    EXPECT(NT_SUCCESS(Status) && Got == OwnerUsr, "Users survives");

    /* Back to the formatter's state. */
    EXPECT(NT_SUCCESS(Remove(kSidSystem, sizeof(kSidSystem))), "remove System");
    EXPECT(NT_SUCCESS(Remove(kSidUsers, sizeof(kSidUsers))), "remove Users");
    EXPECT(NT_SUCCESS(Insert(kSidAdmins, sizeof(kSidAdmins), 0x100)), "restore Admins");
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_btree_collation_sid.img";
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 64ULL << 20, 512, 4096, NULL) != 0)
        return 2;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "mount failed: 0x%x\n", (unsigned)Status);
        return 2;
    }
    QuotaMft = Fix.Vcb->QuotaMftIndex;
    EXPECT(QuotaMft == 24, "$Extend\\$Quota found at mount (MFT %llu)", (unsigned long long)QuotaMft);

    TestSidCollation();
    TestSidIndex();

    Status = NtfsFixtureDismount(&Fix);
    EXPECT(NT_SUCCESS(Status), "dismount = 0x%x", (unsigned)Status);
    EXPECT(NtfsFixtureCheck(&Fix, "after dismount") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);

    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: SID-collation view index insert/find/remove + comparator\n");
    return 0;
}
