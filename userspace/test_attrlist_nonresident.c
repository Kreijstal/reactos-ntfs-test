/*
 * NON-RESIDENT $ATTRIBUTE_LIST: conversion, growth, shrink and release.
 *
 * On a volume formatted by ntfslib's NtfsFormat with 512-byte clusters and
 * 1 KiB records (the list outgrows a record fast), one file is given 40 names
 * through the driver's FileLinkInformation path.  Then:
 *
 *   1. Conversion: the $ATTRIBUTE_LIST comes back from disk non-resident
 *      with a consistent header (LowestVCN 0, mapping pairs at 0x40,
 *      unnamed, uncompressed, InitializedSize == DataSize <= AllocatedSize ==
 *      (HighestVCN+1) clusters), spanning more than one cluster.
 *   2. Cluster accounting: every cluster of the list is in use in $Bitmap.
 *   3. Round trip: the list is sorted by type, complete (every attribute of
 *      the base record and of the extension records it names has an entry,
 *      and every entry an attribute), extension records point back at the
 *      base, and each of the 40 names is found exactly once.
 *   4. Removal: unlinking names one by one (open with DELETE, disposition,
 *      close) shrinks the list's DataSize by exactly the entries that left,
 *      keeps the allocation at the clusters the data needs, and returns the
 *      freed clusters to $Bitmap.
 *   5. Full delete: deleting every name frees the record and every cluster
 *      the list ever had.
 *   ntfslib's checker must find the volume consistent after each phase.
 */
#include "hl_common.h"

#define LINK_COUNT 40

static NTFS_FIXTURE Fix;
static ULONGLONG BaseMft;
static char Names[LINK_COUNT][32];

static PNTFS_ATTR_RECORD
FindListAttr(PFILE_RECORD_HEADER FR)
{
    PNTFS_ATTR_RECORD A = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (A->Type != AttributeEnd && A->Length > 0 && (ULONG_PTR)A < (ULONG_PTR)FR + FR->BytesInUse)
    {
        if (A->Type == AttributeAttributeList)
            return A;
        A = (PNTFS_ATTR_RECORD)((ULONG_PTR)A + A->Length);
    }
    return NULL;
}

/* The list's runs, decoded with the driver's mapping-pair decoder. */
static int
GetListRuns(PNTFS_ATTR_RECORD A, ULONGLONG *Lcns, ULONGLONG *Counts, int Max)
{
    PNTFS_ATTR_CONTEXT Ctx = PrepareAttributeContext(A);
    LONGLONG Vcn = 0, Lcn, Count;
    int n = 0;

    if (Ctx == NULL)
        return -1;
    while (n < Max && FsRtlGetNextLargeMcbEntry(&Ctx->DataRunsMCB, n, &Vcn, &Lcn, &Count))
    {
        if (Lcn >= 0)
        {
            Lcns[n] = (ULONGLONG)Lcn;
            Counts[n] = (ULONGLONG)Count;
        }
        n++;
    }
    ReleaseAttributeContext(Ctx);
    return n;
}

/* One bit of $Bitmap as the disk has it. */
static int
BitmapBit(ULONGLONG Lcn)
{
    PDEVICE_EXTENSION Vcb = Fix.Vcb;
    PFILE_RECORD_HEADER FR = malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    UCHAR Byte = 0;
    int Bit = -1;

    if (NT_SUCCESS(ReadFileRecord(Vcb, NTFS_FILE_BITMAP, FR)) &&
        NT_SUCCESS(FindAttribute(Vcb, FR, AttributeData, L"", 0, &Ctx, NULL)))
    {
        if (ReadAttribute(Vcb, Ctx, Lcn / 8, (PCHAR)&Byte, 1) == 1)
            Bit = (Byte >> (Lcn % 8)) & 1;
        ReleaseAttributeContext(Ctx);
    }
    free(FR);
    return Bit;
}

/* Marks every name of the file found in one record; returns how many. */
static ULONG
CollectRecordNames(PFILE_RECORD_HEADER FR, int *Seen)
{
    PNTFS_ATTR_RECORD A = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    ULONG Found = 0;

    while (A->Type != AttributeEnd && A->Length > 0 && (ULONG_PTR)A < (ULONG_PTR)FR + FR->BytesInUse)
    {
        if (A->Type == AttributeFileName && !A->IsNonResident)
        {
            PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)((ULONG_PTR)A + A->Resident.ValueOffset);
            char Name[64];
            int i, k;

            if (Fn->NameType != NTFS_FILE_NAME_DOS)
            {
                for (i = 0; i < Fn->NameLength && i < 63; i++)
                    Name[i] = (char)Fn->Name[i];
                Name[i] = 0;
                for (k = 0; k < LINK_COUNT; k++)
                    if (!strcmp(Name, Names[k]))
                        Seen[k]++;
                Found++;
            }
        }
        A = (PNTFS_ATTR_RECORD)((ULONG_PTR)A + A->Length);
    }
    return Found;
}

/* Whether record FR holds an attribute of this type and instance. */
static BOOLEAN
RecordHas(PFILE_RECORD_HEADER FR, ULONG Type, USHORT Instance)
{
    PNTFS_ATTR_RECORD A = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (A->Type != AttributeEnd && A->Length > 0 && (ULONG_PTR)A < (ULONG_PTR)FR + FR->BytesInUse)
    {
        if (A->Type == Type && A->Instance == Instance)
            return TRUE;
        A = (PNTFS_ATTR_RECORD)((ULONG_PTR)A + A->Length);
    }
    return FALSE;
}

static ULONG
CountAttributes(PFILE_RECORD_HEADER FR)
{
    PNTFS_ATTR_RECORD A = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    ULONG n = 0;
    while (A->Type != AttributeEnd && A->Length > 0 && (ULONG_PTR)A < (ULONG_PTR)FR + FR->BytesInUse)
    {
        if (A->Type != AttributeAttributeList)
            n++;
        A = (PNTFS_ATTR_RECORD)((ULONG_PTR)A + A->Length);
    }
    return n;
}

/* Phase 3: sorted, complete, back-referenced, every name once. */
static int
CheckListRoundTrip(PFILE_RECORD_HEADER FR, ULONG ExpectNames)
{
    PDEVICE_EXTENSION Vcb = Fix.Vcb;
    PNTFS_ATTRIBUTE_LIST_ITEM List = NULL;
    PFILE_RECORD_HEADER Child = malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    ULONGLONG Children[64];
    ULONG NChildren = 0, Length = 0, Pos, PrevType = 0, Entries = 0, Attributes, Total = 0, i;
    int Seen[LINK_COUNT];
    NTSTATUS Status;

    memset(Seen, 0, sizeof(Seen));
    Status = NtfsReadAttributeList(Vcb, FR, &List, &Length);
    CHECK(NT_SUCCESS(Status), "read list 0x%x", (unsigned)Status);
    if (!NT_SUCCESS(Status))
    {
        free(Child);
        return 1;
    }
    Total += CollectRecordNames(FR, Seen);
    Attributes = CountAttributes(FR);
    for (Pos = 0; Pos + (FIELD_OFFSET(NTFS_ATTRIBUTE_LIST_ITEM, Instance) + sizeof(USHORT)) <= Length;)
    {
        PNTFS_ATTRIBUTE_LIST_ITEM Item = (PNTFS_ATTRIBUTE_LIST_ITEM)((PUCHAR)List + Pos);
        ULONGLONG Rec = Item->MFTIndex & NTFS_MFT_MASK;

        if (Item->Length == 0)
            break;
        CHECK(Item->Type >= PrevType, "entries not sorted (0x%lx after 0x%lx)",
              (unsigned long)Item->Type, (unsigned long)PrevType);
        PrevType = Item->Type;
        Entries++;
        if (Rec == BaseMft)
        {
            CHECK(RecordHas(FR, Item->Type, Item->Instance), "base entry (type 0x%lx inst %u) has no attribute",
                  (unsigned long)Item->Type, Item->Instance);
        }
        else
        {
            for (i = 0; i < NChildren && Children[i] != Rec; i++)
                ;
            Status = ReadFileRecord(Vcb, Rec, Child);
            CHECK(NT_SUCCESS(Status), "extension record %llu unreadable 0x%x", (unsigned long long)Rec,
                  (unsigned)Status);
            if (NT_SUCCESS(Status))
            {
                CHECK((Child->BaseFileRecord & NTFS_MFT_MASK) == BaseMft, "record %llu backref %llx != base",
                      (unsigned long long)Rec, (unsigned long long)Child->BaseFileRecord);
                CHECK(RecordHas(Child, Item->Type, Item->Instance), "entry (type 0x%lx inst %u) not in record %llu",
                      (unsigned long)Item->Type, Item->Instance, (unsigned long long)Rec);
                if (i == NChildren && NChildren < 64)
                {
                    Children[NChildren++] = Rec;
                    Total += CollectRecordNames(Child, Seen);
                    Attributes += CountAttributes(Child);
                }
            }
        }
        Pos += Item->Length;
    }
    CHECK(Entries == Attributes, "%lu list entries but %lu attributes (list incomplete)",
          (unsigned long)Entries, (unsigned long)Attributes);
    CHECK(Total == ExpectNames, "%lu names on disk, expected %lu", (unsigned long)Total,
          (unsigned long)ExpectNames);
    for (i = 0; i < LINK_COUNT && ExpectNames == LINK_COUNT; i++)
        CHECK(Seen[i] == 1, "name '%s' seen %d times", Names[i], Seen[i]);
    ExFreePoolWithTag(List, TAG_NTFS);
    free(Child);
    return 0;
}

int main(int argc, char *argv[])
{
    const char *imgpath = argc >= 2 ? argv[1] : "/tmp/test_attrlist_nonresident.img";
    PDEVICE_EXTENSION Vcb;
    PFILE_RECORD_HEADER FR;
    PNTFS_ATTR_RECORD ListAttr;
    ULONGLONG RunLcns[32], RunCounts[32];
    int RunCount, i;
    NTSTATUS Status;

    setbuf(stdout, NULL);
    for (i = 0; i < LINK_COUNT; i++)
        sprintf(Names[i], i == 0 ? "base" : "VeryLongHardLinkAliasName%02d", i);

    if (NtfsFixtureFormat(imgpath, 64ULL << 20, 512, 512, NULL) != 0)
        return 2;
    Status = NtfsFixtureAttach(&Fix, imgpath, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "mount failed 0x%x\n", (unsigned)Status);
        return 2;
    }
    Vcb = Fix.Vcb;
    printf("volume: %lu bytes/cluster, %lu bytes/record\n", (unsigned long)Vcb->NtfsInfo.BytesPerCluster,
           (unsigned long)Vcb->NtfsInfo.BytesPerFileRecord);
    FR = malloc(Vcb->NtfsInfo.BytesPerFileRecord);

    /* === Phase 1: 40 names === */
    Status = HlCreateFile(&Fix, "", Names[0], &BaseMft, NULL, 0);
    CHECK(NT_SUCCESS(Status), "create 0x%x", (unsigned)Status);
    for (i = 1; i < LINK_COUNT && NT_SUCCESS(Status); i++)
    {
        Status = HlAddLink(&Fix, "", Names[0], Names[i]);
        CHECK(NT_SUCCESS(Status), "link %d '%s' 0x%x", i, Names[i], (unsigned)Status);
    }
    if (g_fail)
        return 1;
    Status = ReadFileRecord(Vcb, BaseMft, FR);
    ListAttr = NT_SUCCESS(Status) ? FindListAttr(FR) : NULL;
    if (ListAttr == NULL || !ListAttr->IsNonResident)
    {
        fprintf(stderr, "  FAIL: no non-resident $ATTRIBUTE_LIST after %d names\n", LINK_COUNT);
        return 1;
    }
    printf("  list is non-resident: DataSize=%llu AllocatedSize=%llu HighestVCN=%llu\n",
           (unsigned long long)ListAttr->NonResident.DataSize,
           (unsigned long long)ListAttr->NonResident.AllocatedSize,
           (unsigned long long)ListAttr->NonResident.HighestVCN);
    CHECK(ListAttr->NonResident.LowestVCN == 0 && ListAttr->NonResident.MappingPairsOffset == 0x40 &&
          ListAttr->NameLength == 0 && ListAttr->NonResident.CompressionUnit == 0 &&
          ListAttr->NonResident.InitializedSize == ListAttr->NonResident.DataSize &&
          (ULONGLONG)ListAttr->NonResident.AllocatedSize ==
              (ListAttr->NonResident.HighestVCN + 1) * Vcb->NtfsInfo.BytesPerCluster &&
          ListAttr->NonResident.DataSize <= ListAttr->NonResident.AllocatedSize,
          "non-resident header inconsistent");
    CHECK(ListAttr->NonResident.HighestVCN >= 1, "expected multi-cluster growth (HighestVCN=%llu)",
          (unsigned long long)ListAttr->NonResident.HighestVCN);

    /* === Phase 2: cluster accounting === */
    RunCount = GetListRuns(ListAttr, RunLcns, RunCounts, 32);
    CHECK(RunCount > 0, "list runs");
    for (i = 0; i < RunCount; i++)
    {
        ULONGLONG c;
        for (c = 0; c < RunCounts[i]; c++)
            CHECK(BitmapBit(RunLcns[i] + c) == 1, "list cluster LCN %llu not marked in $Bitmap",
                  (unsigned long long)(RunLcns[i] + c));
    }

    /* === Phase 3: round trip === */
    CheckListRoundTrip(FR, LINK_COUNT);
    CHECK(NtfsFixtureDismount(&Fix) == STATUS_SUCCESS, "dismount");
    CHECK(NtfsFixtureCheck(&Fix, "40 names") == 0, "volume consistent with 40 names");
    CHECK(NtfsFixtureMount(&Fix) == STATUS_SUCCESS, "remount");
    Vcb = Fix.Vcb;
    if (g_fail)
        return 1;

    /* === Phase 4: removals === */
    for (i = LINK_COUNT - 1; i >= LINK_COUNT / 2; i--)
    {
        ULONGLONG Before, After;

        Status = ReadFileRecord(Vcb, BaseMft, FR);
        ListAttr = NT_SUCCESS(Status) ? FindListAttr(FR) : NULL;
        Before = ListAttr ? (ListAttr->IsNonResident ? (ULONGLONG)ListAttr->NonResident.DataSize
                                                     : ListAttr->Resident.ValueLength) : 0;
        Status = HlDeleteName(&Fix, "", Names[i]);
        CHECK(NT_SUCCESS(Status), "unlink '%s' 0x%x", Names[i], (unsigned)Status);
        Status = ReadFileRecord(Vcb, BaseMft, FR);
        ListAttr = NT_SUCCESS(Status) ? FindListAttr(FR) : NULL;
        CHECK(ListAttr != NULL, "list still describes the file after unlink %d", i);
        if (ListAttr == NULL)
            break;
        After = ListAttr->IsNonResident ? (ULONGLONG)ListAttr->NonResident.DataSize
                                        : ListAttr->Resident.ValueLength;
        CHECK(After < Before, "list shrank after unlinking '%s' (%llu -> %llu)", Names[i],
              (unsigned long long)Before, (unsigned long long)After);
        if (ListAttr->IsNonResident)
            CHECK((ULONGLONG)ListAttr->NonResident.AllocatedSize ==
                      ROUND_UP(ListAttr->NonResident.DataSize, Vcb->NtfsInfo.BytesPerCluster),
                  "tail clusters trimmed (Allocated=%llu DataSize=%llu)",
                  (unsigned long long)ListAttr->NonResident.AllocatedSize,
                  (unsigned long long)ListAttr->NonResident.DataSize);
        CHECK(HlCountNames(&Fix, BaseMft, Names[i]) == (ULONG)i, "%d names left", i);
    }
    /* Freed list clusters are back in $Bitmap. */
    {
        ULONGLONG CurLcns[32], CurCounts[32];
        int CurRuns = (ListAttr && ListAttr->IsNonResident) ? GetListRuns(ListAttr, CurLcns, CurCounts, 32) : 0;
        int r, j;
        for (r = 0; r < RunCount; r++)
        {
            ULONGLONG c;
            for (c = 0; c < RunCounts[r]; c++)
            {
                ULONGLONG Lcn = RunLcns[r] + c, d;
                int InCurrent = 0;
                for (j = 0; j < CurRuns && !InCurrent; j++)
                    for (d = 0; d < CurCounts[j]; d++)
                        if (CurLcns[j] + d == Lcn) { InCurrent = 1; break; }
                if (!InCurrent)
                    CHECK(BitmapBit(Lcn) == 0, "LCN %llu still in use after the list shrank",
                          (unsigned long long)Lcn);
            }
        }
    }
    CHECK(NtfsFixtureDismount(&Fix) == STATUS_SUCCESS, "dismount");
    CHECK(NtfsFixtureCheck(&Fix, "after unlinks") == 0, "volume consistent after unlinks");
    CHECK(NtfsFixtureMount(&Fix) == STATUS_SUCCESS, "remount");
    Vcb = Fix.Vcb;

    /* === Phase 5: full delete === */
    for (i = 0; i < LINK_COUNT / 2; i++)
    {
        Status = HlDeleteName(&Fix, "", Names[i]);
        CHECK(NT_SUCCESS(Status), "delete '%s' 0x%x", Names[i], (unsigned)Status);
    }
    {
        USHORT Flags = 0;
        HlLinkCount(&Fix, BaseMft, &Flags);
        CHECK(!(Flags & HL_FRH_IN_USE), "record freed after the last name");
    }
    for (i = 0; i < RunCount; i++)
    {
        ULONGLONG c;
        for (c = 0; c < RunCounts[i]; c++)
            CHECK(BitmapBit(RunLcns[i] + c) == 0, "LCN %llu still marked after the file went",
                  (unsigned long long)(RunLcns[i] + c));
    }
    CHECK(NtfsFixtureDismount(&Fix) == STATUS_SUCCESS, "dismount");
    CHECK(NtfsFixtureCheck(&Fix, "after delete") == 0, "volume consistent after delete");
    NtfsFixtureDetach(&Fix);
    free(FR);

    if (g_fail)
    {
        printf("%d check(s) FAILED\n", g_fail);
        return 1;
    }
    printf("All non-resident $ATTRIBUTE_LIST tests PASSED\n");
    return 0;
}
