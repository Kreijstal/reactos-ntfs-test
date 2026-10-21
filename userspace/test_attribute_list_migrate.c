/*
 * $ATTRIBUTE_LIST migration of a growing non-resident attribute.
 *
 * When the mapping pairs of a non-resident attribute no longer fit its base
 * file record, the driver moves the attribute to an extension record and
 * describes it in an $ATTRIBUTE_LIST in the base record.  On a volume
 * formatted by ntfslib's NtfsFormat (512-byte clusters, 1 KiB records) and
 * mounted by the driver, the only free space is first made two-cluster
 * holes (small files on a full volume, every other one deleted), so every
 * two clusters an attribute gains are a run of their own.  Then, through the
 * driver's dispatch routines:
 *
 *   Phase A   the unnamed $DATA of a file is written until it migrates;
 *   Phase C1  a named $DATA stream ("file:alt") likewise;
 *   Phase B   a directory's $INDEX_ALLOCATION ($I30) grows, from long names
 *             linked into it, until it migrates.
 *
 * For each, read back from the disk:
 *   - the base record carries an $ATTRIBUTE_LIST and no longer holds the
 *     attribute;
 *   - the list has an entry for the attribute's type and name, StartingVCN
 *     0, naming an extension record other than the base;
 *   - that record belongs to the base (BaseFileRecord), and holds the
 *     attribute, non-resident, LowestVCN 0, with the Instance the list
 *     entry gives;
 *   - FindAttribute on the base reaches it, with HighestVCN covering the
 *     allocation the file reports;
 * and after a remount the data reads back cluster by cluster (A, C1) and
 * every linked name enumerates and opens (B).  ntfslib's checker must find
 * the volume consistent.
 *
 * (The old test called MigrateAttributeToList on hand-built records, and
 * also CoalesceAttributeFromList, the old driver's way back from a list to
 * a single record; see the gate report for what was retired.)
 */
#include "retr_common.h"
#include "hl_common.h"

#define HOLES        1500
#define EXTRA_RUNS   32
#define MAX_RUNS     1200     /* clusters written: two per hole, one run */
#define LINK_FILES   (HOLES - 8)

static WCHAR SmallPath[64];

static VOID
SmallName(ULONG i)
{
    char A[32];
    snprintf(A, sizeof(A), "\\small%04u", i);
    AsciiToW(SmallPath, A);
}

static NTSTATUS
WriteSmall(PCWSTR Path)
{
    PFILE_OBJECT F;
    NTSTATUS Status = NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
    if (NT_SUCCESS(Status))
    {
        /* Two clusters: one would stay resident in a 1 KiB record. */
        Status = WriteTagged(F, 0xFD, 0, 2);
        NtfsFixtureClose(&Fix, F);
    }
    return Status;
}

/* Small files on the whole volume, then every even one deleted: HOLES
 * two-cluster holes are all the free space left. */
static NTSTATUS
MakeHoles(void)
{
    PFILE_OBJECT Fill;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG i, Chunk;

    for (i = 0; NT_SUCCESS(Status) && i < 2 * HOLES; i++)
    {
        SmallName(i);
        Status = WriteSmall(SmallPath);
    }
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreateFile(&Fix, L"\\fill", FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &Fill);
    if (NT_SUCCESS(Status))
    {
        ULONGLONG Vcn = 0;
        for (Chunk = 1024; Chunk != 0; Chunk /= 2)
        {
            while (NT_SUCCESS(WriteTagged(Fill, 0xFC, Vcn, Chunk)))
                Vcn += Chunk;
        }
        NtfsFixtureClose(&Fix, Fill);
    }
    for (i = 0; NT_SUCCESS(Status) && i < 2 * HOLES; i += 2)
    {
        FILE_DISPOSITION_INFORMATION Disp = { TRUE };
        PFILE_OBJECT D;
        SmallName(i);
        Status = NtfsFixtureOpen(&Fix, SmallPath, FILE_NON_DIRECTORY_FILE, &D);
        if (NT_SUCCESS(Status))
        {
            Status = NtfsFixtureSetInformation(&Fix, D, FileDispositionInformation, &Disp, sizeof(Disp), NULL, FALSE);
            NtfsFixtureClose(&Fix, D);
        }
    }
    return Status;
}

static BOOLEAN
NameIs(PNTFS_ATTR_RECORD A, PCWSTR Name)
{
    ULONG n = 0;
    while (Name[n])
        n++;
    return A->NameLength == n &&
           !memcmp((PUCHAR)A + A->NameOffset, Name, n * sizeof(WCHAR));
}

/* The attribute Type/Name in record Rec, NULL if absent. */
static PNTFS_ATTR_RECORD
InRecord(PFILE_RECORD_HEADER Rec, ULONG Type, PCWSTR Name)
{
    PNTFS_ATTR_RECORD A;

    for (A = (PNTFS_ATTR_RECORD)((PUCHAR)Rec + Rec->AttributeOffset);
         A->Type != AttributeEnd && A->Length != 0 &&
         (PUCHAR)A + A->Length <= (PUCHAR)Rec + Fix.Vcb->NtfsInfo.BytesPerFileRecord;
         A = (PNTFS_ATTR_RECORD)((PUCHAR)A + A->Length))
    {
        if (A->Type == Type && NameIs(A, Name))
            return A;
    }
    return NULL;
}

/* Whether Type/Name of base record Mft has left it for an extension record. */
static BOOLEAN
Migrated(ULONGLONG Mft, ULONG Type, PCWSTR Name)
{
    PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    BOOLEAN Yes = FALSE;

    if (NT_SUCCESS(ReadFileRecord(Fix.Vcb, Mft, Rec)))
        Yes = NtfsRecordHasAttributeList(Rec) && InRecord(Rec, Type, Name) == NULL;
    free(Rec);
    return Yes;
}

/* The on-disk shape after the migration, and FindAttribute through it. */
static VOID
CheckShape(const char *Label, ULONGLONG Mft, ULONG Type, PCWSTR Name, ULONGLONG Clusters)
{
    ULONG RecSize = Fix.Vcb->NtfsInfo.BytesPerFileRecord;
    PFILE_RECORD_HEADER Base = malloc(RecSize), Child = malloc(RecSize);
    PNTFS_ATTRIBUTE_LIST_ITEM List = NULL, Entry = NULL;
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    ULONG Length = 0, Off;
    NTSTATUS Status;

    Status = ReadFileRecord(Fix.Vcb, Mft, Base);
    CHECK(NT_SUCCESS(Status), "%s: base record readable 0x%x", Label, (unsigned)Status);
    if (!NT_SUCCESS(Status))
        goto Out;
    CHECK(NtfsRecordHasAttributeList(Base), "%s: base record has an $ATTRIBUTE_LIST", Label);
    CHECK(InRecord(Base, Type, Name) == NULL, "%s: the attribute left the base record", Label);

    Status = NtfsReadAttributeList(Fix.Vcb, Base, &List, &Length);
    CHECK(NT_SUCCESS(Status), "%s: attribute list readable 0x%x", Label, (unsigned)Status);
    for (Off = 0; NT_SUCCESS(Status) && Off + FIELD_OFFSET(NTFS_ATTRIBUTE_LIST_ITEM, Instance) + sizeof(USHORT) <= Length;)
    {
        PNTFS_ATTRIBUTE_LIST_ITEM It = (PNTFS_ATTRIBUTE_LIST_ITEM)((PUCHAR)List + Off);
        ULONG n = 0;

        if (It->Length == 0)
            break;
        while (Name[n])
            n++;
        if (It->Type == Type && It->NameLength == n && It->StartingVCN == 0 &&
            !memcmp((PUCHAR)It + It->NameOffset, Name, n * sizeof(WCHAR)))
        {
            Entry = It;
        }
        Off += It->Length;
    }
    CHECK(Entry != NULL, "%s: list entry for the attribute at VCN 0", Label);
    if (Entry != NULL)
    {
        ULONGLONG ChildIndex = Entry->MFTIndex & NTFS_MFT_MASK;
        PNTFS_ATTR_RECORD A;

        CHECK(ChildIndex != Mft, "%s: list entry names an extension record (%llu)", Label,
              (unsigned long long)ChildIndex);
        Status = ReadFileRecord(Fix.Vcb, ChildIndex, Child);
        CHECK(NT_SUCCESS(Status), "%s: extension record readable 0x%x", Label, (unsigned)Status);
        if (NT_SUCCESS(Status))
        {
            CHECK((Child->BaseFileRecord & NTFS_MFT_MASK) == Mft, "%s: extension record belongs to the base", Label);
            A = InRecord(Child, Type, Name);
            CHECK(A != NULL, "%s: extension record holds the attribute", Label);
            if (A != NULL)
            {
                CHECK(A->IsNonResident, "%s: migrated attribute is non-resident", Label);
                CHECK(A->Instance == Entry->Instance, "%s: Instance %u, list says %u", Label,
                      A->Instance, Entry->Instance);
                CHECK(A->IsNonResident && A->NonResident.LowestVCN == 0, "%s: LowestVCN 0", Label);
            }
        }
    }

    Status = FindAttribute(Fix.Vcb, Base, Type, Name, (ULONG)wcslen(Name), &Ctx, NULL);
    CHECK(NT_SUCCESS(Status), "%s: FindAttribute through the list 0x%x", Label, (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        CHECK(Ctx->pRecord->IsNonResident &&
              Ctx->pRecord->NonResident.HighestVCN + 1 == Clusters,
              "%s: HighestVCN %llu, allocation %llu clusters", Label,
              (unsigned long long)Ctx->pRecord->NonResident.HighestVCN, (unsigned long long)Clusters);
        ReleaseAttributeContext(Ctx);
    }
Out:
    if (List)
        ExFreePoolWithTag(List, TAG_NTFS);
    free(Base);
    free(Child);
}

static ULONGLONG
AllocationClusters(PFILE_OBJECT F)
{
    FILE_STANDARD_INFORMATION Std;
    if (!NT_SUCCESS(NtfsFixtureQueryInformation(&Fix, F, FileStandardInformation, &Std, sizeof(Std), NULL)))
        return 0;
    return (ULONGLONG)Std.AllocationSize.QuadPart / Cluster;
}

/* Phases A and C1: Path's data written a cluster at a time (a run per
 * hole) until it migrates, then EXTRA_RUNS more clusters. */
static VOID
GrowStream(const char *Label, PCWSTR Path, PCWSTR Name, ULONG FileId, PULONG Written)
{
    PFILE_OBJECT F;
    ULONGLONG Mft;
    ULONG i, Stop = MAX_RUNS;
    BOOLEAN Moved = FALSE;
    NTSTATUS Status;

    *Written = 0;
    Status = NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, &F);
    CHECK(NT_SUCCESS(Status), "%s: create 0x%x", Label, (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    Mft = NtfsFixtureFcb(F)->MFTIndex;
    for (i = 0; i < Stop; i++)
    {
        Status = WriteTagged(F, FileId, i, 1);
        if (!NT_SUCCESS(Status))
            break;
        *Written = i + 1;
        if (!Moved && Migrated(Mft, AttributeData, Name))
        {
            Moved = TRUE;
            Stop = i + 1 + EXTRA_RUNS;
            printf("  %s: migrated after %u runs\n", Label, i + 1);
        }
    }
    CHECK(NT_SUCCESS(Status), "%s: write at VCN %u 0x%x", Label, i, (unsigned)Status);
    CHECK(Moved, "%s: $DATA moved to an extension record within %u runs", Label, MAX_RUNS);
    Status = Settle(&F);
    CHECK(NT_SUCCESS(Status), "%s: reopen 0x%x", Label, (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return;
    CHECK(AllocationClusters(F) == *Written, "%s: allocation %llu clusters, %u written", Label,
          (unsigned long long)AllocationClusters(F), *Written);
    CheckShape(Label, Mft, AttributeData, Name, AllocationClusters(F));
    NtfsFixtureClose(&Fix, F);
}

static VOID
ReadBack(const char *Label, PCWSTR Path, ULONG FileId, ULONG Clusters)
{
    PUCHAR Got = malloc(Cluster), Want = malloc(Cluster);
    PFILE_OBJECT F;
    ULONG_PTR Done;
    NTSTATUS Status;
    ULONG i;

    Status = NtfsFixtureCreate(&Fix, NULL, Path, FILE_READ_DATA | SYNCHRONIZE, 0, FILE_SHARE_READ, FILE_OPEN,
                               FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    CHECK(NT_SUCCESS(Status), "%s: open after remount 0x%x", Label, (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        for (i = 0; i < Clusters; i++)
        {
            TagCluster(Want, FileId, i);
            Status = NtfsFixtureRead(&Fix, F, (LONGLONG)i * Cluster, Got, Cluster, FALSE, &Done);
            if (!NT_SUCCESS(Status) || Done != Cluster || memcmp(Got, Want, Cluster))
            {
                CHECK(FALSE, "%s: cluster %u reads back (0x%x)", Label, i, (unsigned)Status);
                break;
            }
        }
        NtfsFixtureClose(&Fix, F);
    }
    free(Got);
    free(Want);
}

/* "\\dir\\LongLinkedName..." for small file i. */
static VOID
LinkName(char *Out, size_t Size, ULONG i)
{
    snprintf(Out, Size, "IndexAllocationMigrationLongName%04u", i);
}

/* Phase B: the odd small files linked into \dir under long names until
 * $I30's $INDEX_ALLOCATION migrates, then EXTRA_RUNS more names. */
static VOID
GrowIndex(PULONG Linked)
{
    static const WCHAR I30[] = L"$I30";
    UCHAR Buf[sizeof(FILE_LINK_INFORMATION) + 256];
    PFILE_LINK_INFORMATION Info = (PVOID)Buf;
    PFILE_OBJECT D, F;
    ULONGLONG Mft;
    ULONG i, Stop = LINK_FILES;
    BOOLEAN Moved = FALSE;
    NTSTATUS Status;

    *Linked = 0;
    Status = HlCreateDirectory(&Fix, "\\dir");
    CHECK(NT_SUCCESS(Status), "B: create directory 0x%x", (unsigned)Status);
    Status = NtfsFixtureOpen(&Fix, L"\\dir", FILE_DIRECTORY_FILE, &D);
    if (!NT_SUCCESS(Status))
        return;
    Mft = NtfsFixtureFcb(D)->MFTIndex;
    NtfsFixtureClose(&Fix, D);

    for (i = 0; i < Stop; i++)
    {
        char Name[64], Full[80];

        SmallName(2 * i + 1);
        Status = NtfsFixtureCreate(&Fix, NULL, SmallPath, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
        if (!NT_SUCCESS(Status))
            break;
        LinkName(Name, sizeof(Name), i);
        snprintf(Full, sizeof(Full), "\\dir\\%s", Name);
        memset(Buf, 0, sizeof(Buf));
        AsciiToW(Info->FileName, Full);
        Info->FileNameLength = (ULONG)strlen(Full) * sizeof(WCHAR);
        Info->ReplaceIfExists = FALSE;
        Status = NtfsFixtureSetInformation(&Fix, F, FileLinkInformation, Info,
                                           FIELD_OFFSET(FILE_LINK_INFORMATION, FileName) + Info->FileNameLength,
                                           NULL, FALSE);
        NtfsFixtureClose(&Fix, F);
        if (!NT_SUCCESS(Status))
            break;
        *Linked = i + 1;
        if (!Moved && Migrated(Mft, AttributeIndexAllocation, I30))
        {
            Moved = TRUE;
            Stop = i + 1 + EXTRA_RUNS;
            printf("  B: $INDEX_ALLOCATION migrated after %u names\n", i + 1);
        }
    }
    CHECK(NT_SUCCESS(Status), "B: link %u 0x%x", i, (unsigned)Status);
    CHECK(Moved, "B: $INDEX_ALLOCATION moved to an extension record within %u names", LINK_FILES);
    if (Moved)
    {
        PFILE_RECORD_HEADER Rec = malloc(Fix.Vcb->NtfsInfo.BytesPerFileRecord);
        PNTFS_ATTR_CONTEXT Ctx = NULL;
        ULONGLONG Clusters = 0;

        /* The allocation the index has, from its $INDEX_ALLOCATION size. */
        if (NT_SUCCESS(ReadFileRecord(Fix.Vcb, Mft, Rec)) &&
            NT_SUCCESS(FindAttribute(Fix.Vcb, Rec, AttributeIndexAllocation, I30, 4, &Ctx, NULL)))
        {
            Clusters = Ctx->pRecord->NonResident.AllocatedSize / Cluster;
            ReleaseAttributeContext(Ctx);
        }
        free(Rec);
        CheckShape("B", Mft, AttributeIndexAllocation, I30, Clusters);
    }
}

static VOID
CheckLinks(ULONG Linked)
{
    static char Names[LINK_FILES][64];
    const char *Prefix = "IndexAllocationMigrationLongName";
    ULONG i;
    int n = HlEnumDir(&Fix, "\\dir", Names, LINK_FILES, &Prefix, 1);

    CHECK(n == (int)Linked, "B: directory enumerates %d names, %u linked", n, Linked);
    for (i = 0; i < Linked; i++)
    {
        char Name[64];
        NTSTATUS Status;

        LinkName(Name, sizeof(Name), i);
        CHECK(i >= (ULONG)n || !strcmp(Names[i], Name), "B: name %u enumerates in order (%s)", i, Names[i]);
        Status = HlOpenName(&Fix, "\\dir", Name, NULL);
        if (!NT_SUCCESS(Status))
        {
            CHECK(FALSE, "B: '%s' opens 0x%x", Name, (unsigned)Status);
            break;
        }
    }
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_attribute_list_migrate.img";
    ULONG DataRuns = 0, StreamRuns = 0, Linked = 0;
    NTSTATUS Status;

    setbuf(stdout, NULL);
    if (NtfsFixtureFormat(Img, 64ULL << 20, 512, 512, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }
    Cluster = Fix.Vcb->NtfsInfo.BytesPerCluster;
    Status = MakeHoles();
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not leave one-cluster holes 0x%x\n", (unsigned)Status);
        return 1;
    }

    printf("== Phase A: unnamed $DATA ==\n");
    GrowStream("A", L"\\data", L"", 0xA1, &DataRuns);
    printf("== Phase C1: named $DATA ==\n");
    Status = HlCreateFile(&Fix, "", "streamed", &(ULONGLONG){0}, NULL, 0);
    CHECK(NT_SUCCESS(Status), "C1: create the file 0x%x", (unsigned)Status);
    GrowStream("C1", L"\\streamed:alt", L"alt", 0xC1, &StreamRuns);
    printf("== Phase B: $INDEX_ALLOCATION ==\n");
    GrowIndex(&Linked);

    Status = NtfsFixtureDismount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    CHECK(NT_SUCCESS(Status), "remount 0x%x", (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        ReadBack("A", L"\\data", 0xA1, DataRuns);
        ReadBack("C1", L"\\streamed:alt", 0xC1, StreamRuns);
        CheckLinks(Linked);
        Status = NtfsFixtureDismount(&Fix);
        CHECK(NT_SUCCESS(Status), "final dismount 0x%x", (unsigned)Status);
    }
    CHECK(NtfsFixtureCheck(&Fix, "after migrations") == 0, "volume consistent after the migrations");
    NtfsFixtureDetach(&Fix);

    if (g_fail)
    {
        printf("FAIL: %d check(s)\n", g_fail);
        return 1;
    }
    printf("PASS: unnamed $DATA, named $DATA and $INDEX_ALLOCATION migrate to extension records\n");
    return 0;
}
