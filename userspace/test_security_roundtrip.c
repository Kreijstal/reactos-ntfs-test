/*
 * Per-file $SECURITY_DESCRIPTOR (the NT4-era form, not \$Secure) through the
 * driver's security requests.
 *
 * Formats a volume with ntfslib's NtfsFormat and mounts it with the driver.
 * Two files are given the legacy shape a volume from before NTFS 3.0 has:
 * $STANDARD_INFORMATION's security ID 0, and
 *   - file A: its own resident $SECURITY_DESCRIPTOR attribute,
 *   - file B: no descriptor at all.
 * Then, through IRP_MJ_QUERY_SECURITY / IRP_MJ_SET_SECURITY:
 *   (a) A reads back exactly its stored descriptor; a buffer one byte short
 *       is STATUS_BUFFER_TOO_SMALL and reports the length needed;
 *   (b) B (no descriptor) reads back a descriptor that lets everyone in
 *       (no DACL, or a DACL whose only ACE allows Everyone all access);
 *   (c) setting a new descriptor on A reads back the new owner and DACL, and
 *       moves A to \$Secure: the $SECURITY_DESCRIPTOR attribute is gone and
 *       the security ID is no longer 0;
 *   (d) setting another descriptor of the same size replaces it;
 *   (e) everything persists across a dismount and remount, and the volume
 *       stays consistent for ntfslib's checker.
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

static const UCHAR kSidAdmins[] = { 1, 2, 0, 0, 0, 0, 0, 5, 0x20, 0, 0, 0, 0x20, 2, 0, 0 };
static const UCHAR kSidUsers[]  = { 1, 2, 0, 0, 0, 0, 0, 5, 0x20, 0, 0, 0, 0x21, 2, 0, 0 };
static const UCHAR kSidSystem[] = { 1, 1, 0, 0, 0, 0, 0, 5, 0x12, 0, 0, 0 };
static const UCHAR kSidWorld[]  = { 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 };

/* Self-relative: header, owner, group, DACL with one ACCESS_ALLOWED ACE. */
static ULONG
BuildSd(PUCHAR Sd, const UCHAR *Owner, ULONG OwnerLen, const UCHAR *Group, ULONG GroupLen,
        const UCHAR *AceSid, ULONG AceSidLen, ULONG Mask)
{
    ULONG Off = 20, AceLen = 8 + AceSidLen, AclLen = 8 + AceLen;

    memset(Sd, 0, 20);
    Sd[0] = 1;                                   /* Revision */
    *(USHORT *)(Sd + 2) = SE_DACL_PRESENT | SE_SELF_RELATIVE;
    *(ULONG *)(Sd + 4) = Off;                    /* Owner */
    memcpy(Sd + Off, Owner, OwnerLen); Off += OwnerLen;
    *(ULONG *)(Sd + 8) = Off;                    /* Group */
    memcpy(Sd + Off, Group, GroupLen); Off += GroupLen;
    *(ULONG *)(Sd + 16) = Off;                   /* Dacl */
    Sd[Off] = ACL_REVISION; Sd[Off + 1] = 0;
    *(USHORT *)(Sd + Off + 2) = (USHORT)AclLen;
    *(USHORT *)(Sd + Off + 4) = 1;               /* AceCount */
    *(USHORT *)(Sd + Off + 6) = 0;
    Off += 8;
    Sd[Off] = ACCESS_ALLOWED_ACE_TYPE; Sd[Off + 1] = 0;
    *(USHORT *)(Sd + Off + 2) = (USHORT)AceLen;
    *(ULONG *)(Sd + Off + 4) = Mask;
    memcpy(Sd + Off + 8, AceSid, AceSidLen);
    return Off + 8 + AceSidLen;
}

/* The part of a self-relative descriptor at a header offset slot. */
static const UCHAR *
Part(const UCHAR *Sd, ULONG Slot)
{
    ULONG Off = *(const ULONG *)(Sd + Slot);
    return Off ? Sd + Off : NULL;
}

static BOOLEAN
SameSid(const UCHAR *A, const UCHAR *B)
{
    return A && B && A[1] == B[1] && !memcmp(A, B, 8 + 4 * A[1]);
}

static BOOLEAN
SameAcl(const UCHAR *A, const UCHAR *B)
{
    return A && B && *(const USHORT *)(A + 2) == *(const USHORT *)(B + 2) &&
           !memcmp(A, B, *(const USHORT *)(A + 2));
}

/* Gives a file the shape of a pre-3.0 file: security ID 0, and the
 * descriptor (if any) in its own $SECURITY_DESCRIPTOR attribute. */
static NTSTATUS
MakeLegacy(PCWSTR Path, const UCHAR *Sd, ULONG SdLength)
{
    PFILE_OBJECT F;
    ULONGLONG Mft;
    PFILE_RECORD_HEADER Rec;
    PSTANDARD_INFORMATION Std;
    NTSTATUS Status;

    Status = NtfsFixtureOpen(&Fix, Path, 0, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    Mft = NtfsFixtureFcb(F)->MFTIndex;
    NtfsFixtureClose(&Fix, F);

    /* The record is edited offline, as on a volume from an older system. */
    Status = NtfsFixtureDismount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
        return Status;
    Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    Status = ReadFileRecord(Fix.Vcb, Mft, Rec);
    if (NT_SUCCESS(Status))
    {
        Std = GetStandardInformationFromRecord(Fix.Vcb, Rec);
        if (Std == NULL)
            Status = STATUS_FILE_CORRUPT_ERROR;
        else
            Std->SecurityId = 0;
    }
    if (NT_SUCCESS(Status) && Sd != NULL)
        Status = AddResidentAttribute(Fix.Vcb, Rec, AttributeSecurityDescriptor, L"", 0, Sd, SdLength);
    if (NT_SUCCESS(Status))
        Status = UpdateFileRecord(Fix.Vcb, Mft, Rec);
    free(Rec);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureDismount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    return Status;
}

static NTSTATUS
QuerySd(PCWSTR Path, PUCHAR Out, ULONG OutLength, PULONG_PTR Returned)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreate(&Fix, NULL, Path, READ_CONTROL | SYNCHRONIZE, 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    *Returned = 0;
    Status = NtfsFixtureQuerySecurity(&Fix, F, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
                                      DACL_SECURITY_INFORMATION, Out, OutLength, Returned);
    NtfsFixtureClose(&Fix, F);
    return Status;
}

static NTSTATUS
SetSd(PCWSTR Path, PUCHAR Sd)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreate(&Fix, NULL, Path, WRITE_OWNER | WRITE_DAC | SYNCHRONIZE, 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureSetSecurity(&Fix, F, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
                                    DACL_SECURITY_INFORMATION, Sd);
    NtfsFixtureClose(&Fix, F);
    return Status;
}

/* Whether the file's record still has the legacy form. */
static void
RecordForm(PCWSTR Path, PBOOLEAN HasAttribute, PULONG SecurityId)
{
    PFILE_OBJECT F;
    PFILE_RECORD_HEADER Rec;
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    PSTANDARD_INFORMATION Std;

    *HasAttribute = FALSE;
    *SecurityId = 0xFFFFFFFF;
    if (!NT_SUCCESS(NtfsFixtureOpen(&Fix, Path, 0, &F)))
        return;
    Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    if (NT_SUCCESS(ReadFileRecord(Fix.Vcb, NtfsFixtureFcb(F)->MFTIndex, Rec)))
    {
        if (NT_SUCCESS(FindAttribute(Fix.Vcb, Rec, AttributeSecurityDescriptor, L"", 0, &Ctx, NULL)))
        {
            *HasAttribute = TRUE;
            ReleaseAttributeContext(Ctx);
        }
        Std = GetStandardInformationFromRecord(Fix.Vcb, Rec);
        if (Std)
            *SecurityId = Std->SecurityId;
    }
    free(Rec);
    NtfsFixtureClose(&Fix, F);
}

static void
TestSecurityRoundTrip(void)
{
    UCHAR Legacy[128], New1[128], New2[128], Got[256];
    ULONG LegacyLen, New1Len, New2Len;
    ULONG_PTR Returned;
    PFILE_OBJECT F;
    BOOLEAN HasAttr;
    ULONG SecurityId;
    NTSTATUS Status;

    LegacyLen = BuildSd(Legacy, kSidSystem, sizeof(kSidSystem), kSidSystem, sizeof(kSidSystem),
                        kSidWorld, sizeof(kSidWorld), FILE_ALL_ACCESS);
    New1Len = BuildSd(New1, kSidAdmins, sizeof(kSidAdmins), kSidSystem, sizeof(kSidSystem),
                      kSidUsers, sizeof(kSidUsers), FILE_GENERIC_READ);
    New2Len = BuildSd(New2, kSidAdmins, sizeof(kSidAdmins), kSidSystem, sizeof(kSidSystem),
                      kSidUsers, sizeof(kSidUsers), FILE_GENERIC_READ | FILE_GENERIC_WRITE);
    EXPECT(New1Len == New2Len, "same-size descriptors");

    Status = NtfsFixtureCreateFile(&Fix, L"\\A", FILE_NON_DIRECTORY_FILE, &F);
    EXPECT(NT_SUCCESS(Status), "create A = 0x%x", (unsigned)Status);
    if (NT_SUCCESS(Status)) NtfsFixtureClose(&Fix, F);
    Status = NtfsFixtureCreateFile(&Fix, L"\\B", FILE_NON_DIRECTORY_FILE, &F);
    EXPECT(NT_SUCCESS(Status), "create B = 0x%x", (unsigned)Status);
    if (NT_SUCCESS(Status)) NtfsFixtureClose(&Fix, F);

    Status = MakeLegacy(L"\\A", Legacy, LegacyLen);
    EXPECT(NT_SUCCESS(Status), "legacy A = 0x%x", (unsigned)Status);
    Status = MakeLegacy(L"\\B", NULL, 0);
    EXPECT(NT_SUCCESS(Status), "legacy B = 0x%x", (unsigned)Status);
    RecordForm(L"\\A", &HasAttr, &SecurityId);
    EXPECT(HasAttr && SecurityId == 0, "A has the legacy form");

    /* (a) the stored descriptor */
    Status = QuerySd(L"\\A", Got, sizeof(Got), &Returned);
    EXPECT(NT_SUCCESS(Status), "query A = 0x%x", (unsigned)Status);
    EXPECT(Returned == LegacyLen && !memcmp(Got, Legacy, LegacyLen),
           "A reads back its stored descriptor (%lu bytes, want %u)", (unsigned long)Returned, LegacyLen);
    Status = QuerySd(L"\\A", Got, LegacyLen - 1, &Returned);
    EXPECT(Status == STATUS_BUFFER_TOO_SMALL && Returned == LegacyLen,
           "short buffer = 0x%x, needs %lu", (unsigned)Status, (unsigned long)Returned);

    /* (b) no descriptor at all */
    Status = QuerySd(L"\\B", Got, sizeof(Got), &Returned);
    EXPECT(NT_SUCCESS(Status), "query B = 0x%x", (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        USHORT Control = *(USHORT *)(Got + 2);
        const UCHAR *Dacl = (Control & SE_DACL_PRESENT) ? Part(Got, 16) : NULL;
        BOOLEAN Open = Dacl == NULL;
        if (Dacl && *(const USHORT *)(Dacl + 4) == 1)
        {
            const UCHAR *Ace = Dacl + 8;
            Open = Ace[0] == ACCESS_ALLOWED_ACE_TYPE && SameSid(Ace + 8, kSidWorld) &&
                   ((*(const ULONG *)(Ace + 4) & FILE_ALL_ACCESS) == FILE_ALL_ACCESS ||
                    (*(const ULONG *)(Ace + 4) & GENERIC_ALL));
        }
        EXPECT(Open, "B's descriptor lets everyone in");
    }

    /* (c) set: new owner/DACL, moved to $Secure */
    Status = SetSd(L"\\A", New1);
    EXPECT(NT_SUCCESS(Status), "set A = 0x%x", (unsigned)Status);
    Status = QuerySd(L"\\A", Got, sizeof(Got), &Returned);
    EXPECT(NT_SUCCESS(Status) && SameSid(Part(Got, 4), kSidAdmins) && SameAcl(Part(Got, 16), Part(New1, 16)),
           "A reads back the new owner and DACL (0x%x)", (unsigned)Status);
    RecordForm(L"\\A", &HasAttr, &SecurityId);
    EXPECT(!HasAttr && SecurityId != 0 && SecurityId != 0xFFFFFFFF,
           "A moved to $Secure (attribute %d, id %u)", HasAttr, SecurityId);

    /* (d) same-size overwrite */
    Status = SetSd(L"\\A", New2);
    EXPECT(NT_SUCCESS(Status), "overwrite A = 0x%x", (unsigned)Status);
    Status = QuerySd(L"\\A", Got, sizeof(Got), &Returned);
    EXPECT(NT_SUCCESS(Status) && SameAcl(Part(Got, 16), Part(New2, 16)), "A reads back the overwrite");

    /* (e) persistence */
    Status = NtfsFixtureDismount(&Fix);
    EXPECT(NT_SUCCESS(Status), "dismount = 0x%x", (unsigned)Status);
    EXPECT(NtfsFixtureCheck(&Fix, "after security round trip") == 0, "volume consistent");
    Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status), "remount = 0x%x", (unsigned)Status);
    Status = QuerySd(L"\\A", Got, sizeof(Got), &Returned);
    EXPECT(NT_SUCCESS(Status) && SameSid(Part(Got, 4), kSidAdmins) && SameAcl(Part(Got, 16), Part(New2, 16)),
           "A's descriptor persists");
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_security_roundtrip.img";
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 32ULL << 20, 512, 4096, NULL) != 0)
        return 2;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not mount the formatted volume (0x%x)\n", (unsigned)Status);
        return 1;
    }

    TestSecurityRoundTrip();

    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: per-file $SECURITY_DESCRIPTOR read, conversion and round-trip\n");
    return 0;
}
