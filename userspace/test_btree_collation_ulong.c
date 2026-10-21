/*
 * ULONG-collated view index (shape of $Quota:$Q).
 *
 * Formats a volume with ntfslib's NtfsFormat, which creates
 * \$Extend\$Quota with a COLLATION_NTOFS_ULONG $Q index, mounts it with the
 * driver and drives the driver's generic view-index operations on that
 * index -- the ones quotas.c uses for owner records:
 *
 *  (a) CompareTreeKeys(COLLATION_NTOFS_ULONG) is an unsigned total order
 *  (b) inserts in shuffled order come back in ascending key order
 *      (NtfsVisitIndexEntries), past what the index root holds, so the
 *      index grows an allocation and splits
 *  (c) lookups (NtfsFindIndexEntry) round-trip the data byte for byte; a
 *      missing key is STATUS_OBJECT_NAME_NOT_FOUND
 *  (d) a key is unique: inserting it again is a collision, and updating its
 *      data (remove + insert, as NtfsWriteQuotaEntry does) leaves one entry
 *      with the new data
 *  (e) removing every key empties the index of them; removing one again is
 *      STATUS_OBJECT_NAME_NOT_FOUND
 * and the volume stays consistent for ntfslib's checker, before and after a
 * remount.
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

#define NUM_KEYS 400

static NTFS_FIXTURE Fix;
static ULONGLONG QuotaMft;

/* ---- (a) comparator ------------------------------------------------- */

static LONG
CompareUlongKeys(ULONG A, ULONG B)
{
    PINDEX_ENTRY_ATTRIBUTE Ea = NtfsAllocateViewIndexEntry(&A, sizeof(A), NULL, 0);
    PINDEX_ENTRY_ATTRIBUTE Eb = NtfsAllocateViewIndexEntry(&B, sizeof(B), NULL, 0);
    B_TREE_KEY Ka, Kb, End;
    LONG Cmp;

    memset(&Ka, 0, sizeof(Ka));
    memset(&Kb, 0, sizeof(Kb));
    memset(&End, 0, sizeof(End));
    /* A key followed by NULL is the end key; both are real keys here. */
    Ka.IndexEntry = Ea; Ka.NextKey = &End;
    Kb.IndexEntry = Eb; Kb.NextKey = &End;
    Cmp = CompareTreeKeys(&Ka, &Kb, COLLATION_NTOFS_ULONG, FALSE);
    ExFreePoolWithTag(Ea, TAG_NTFS);
    ExFreePoolWithTag(Eb, TAG_NTFS);
    return Cmp;
}

static void
TestCollationComparator(void)
{
    LONG cmp;

    cmp = CompareUlongKeys(10, 10);
    EXPECT(cmp == 0, "10 == 10 -> %ld", (long)cmp);
    cmp = CompareUlongKeys(10, 20);
    EXPECT(cmp < 0, "10 < 20 -> %ld", (long)cmp);
    cmp = CompareUlongKeys(0xFFFFFFFF, 10);
    EXPECT(cmp > 0, "max > 10 -> %ld", (long)cmp);
    cmp = CompareUlongKeys(1, 0xFFFFFFFF);
    EXPECT(cmp < 0, "1 < max -> %ld", (long)cmp);
    /* ULONG collation compares values, not bytes: 0x100 > 0xFF although
     * its first byte is smaller. */
    cmp = CompareUlongKeys(0x100, 0xFF);
    EXPECT(cmp > 0, "0x100 > 0xff -> %ld", (long)cmp);
}

/* ---- index helpers -------------------------------------------------- */

static NTSTATUS
Insert(ULONG Key, ULONG Value)
{
    PINDEX_ENTRY_ATTRIBUTE E = NtfsAllocateViewIndexEntry(&Key, sizeof(Key), &Value, sizeof(Value));
    NTSTATUS Status = NtfsInsertIndexEntry(Fix.Vcb, QuotaMft, L"$Q", 2, E, FALSE);
    ExFreePoolWithTag(E, TAG_NTFS);
    return Status;
}

static NTSTATUS
Remove(ULONG Key)
{
    PINDEX_ENTRY_ATTRIBUTE E = NtfsAllocateViewIndexEntry(&Key, sizeof(Key), NULL, 0);
    NTSTATUS Status = NtfsRemoveIndexEntry(Fix.Vcb, QuotaMft, L"$Q", 2, E, FALSE);
    ExFreePoolWithTag(E, TAG_NTFS);
    return Status;
}

static NTSTATUS
Find(ULONG Key, PULONG Value, PULONG DataLength)
{
    PINDEX_ENTRY_ATTRIBUTE S = NtfsAllocateViewIndexEntry(&Key, sizeof(Key), NULL, 0);
    PINDEX_ENTRY_ATTRIBUTE F = NULL;
    NTSTATUS Status = NtfsFindIndexEntry(Fix.Vcb, QuotaMft, L"$Q", 2, S, &F);

    ExFreePoolWithTag(S, TAG_NTFS);
    if (NT_SUCCESS(Status) && F != NULL)
    {
        *DataLength = F->Data.ViewIndex.DataLength;
        if (F->Data.ViewIndex.DataLength >= sizeof(ULONG))
            memcpy(Value, (PUCHAR)F + F->Data.ViewIndex.DataOffset, sizeof(ULONG));
        ExFreePoolWithTag(F, TAG_NTFS);
    }
    return Status;
}

typedef struct _WALK
{
    ULONG Count;
    ULONG Errors;
    BOOLEAN HasPrev;
    ULONG Prev;
} WALK;

static BOOLEAN
WalkVisitor(PINDEX_ENTRY_ATTRIBUTE Entry, PVOID Context)
{
    WALK *W = Context;
    ULONG Key;

    if (Entry->KeyLength != sizeof(ULONG))
    {
        W->Errors++;
        return TRUE;
    }
    memcpy(&Key, &Entry->FileName, sizeof(Key));
    if (W->HasPrev && W->Prev >= Key)
    {
        fprintf(stderr, "  SORT ERROR: %u >= %u\n", W->Prev, Key);
        W->Errors++;
    }
    W->Prev = Key;
    W->HasPrev = TRUE;
    W->Count++;
    return TRUE;
}

/* Every key, lowest to highest ULONG (the bounds are inclusive keys). */
static NTSTATUS
Walk(WALK *W)
{
    ULONG LowKey = 0, HighKey = 0xFFFFFFFF;
    PINDEX_ENTRY_ATTRIBUTE Low = NtfsAllocateViewIndexEntry(&LowKey, sizeof(LowKey), NULL, 0);
    PINDEX_ENTRY_ATTRIBUTE High = NtfsAllocateViewIndexEntry(&HighKey, sizeof(HighKey), NULL, 0);
    NTSTATUS Status;

    memset(W, 0, sizeof(*W));
    Status = NtfsVisitIndexEntries(Fix.Vcb, QuotaMft, L"$Q", 2, Low, High, WalkVisitor, W);
    ExFreePoolWithTag(Low, TAG_NTFS);
    ExFreePoolWithTag(High, TAG_NTFS);
    return Status;
}

/* ---- (b)..(e) ------------------------------------------------------- */

static void
TestInsertsAreSorted(void)
{
    NTSTATUS Status;
    ULONG i, Base, *Keys;
    WALK W;

    /* The formatter's own owner records (defaults, Administrators). */
    Status = Walk(&W);
    EXPECT(NT_SUCCESS(Status), "walk of the fresh $Q = 0x%x", (unsigned)Status);
    EXPECT(W.Errors == 0, "fresh $Q in order");
    Base = W.Count;
    EXPECT(Base == 2, "fresh $Q holds the formatter's 2 records (got %u)", Base);

    Keys = calloc(NUM_KEYS, sizeof(ULONG));
    /* Keys 0x10000 + i*13: clear of the formatter's 1 and 0x100. */
    for (i = 0; i < NUM_KEYS; i++)
        Keys[i] = 0x10000 + i * 13;
    for (i = 0; i + 1 < NUM_KEYS; i += 2)
    {
        ULONG t = Keys[i]; Keys[i] = Keys[i + 1]; Keys[i + 1] = t;
    }
    for (i = 0; i < NUM_KEYS / 2; i++)
    {
        ULONG t = Keys[i]; Keys[i] = Keys[NUM_KEYS - 1 - i]; Keys[NUM_KEYS - 1 - i] = t;
    }

    for (i = 0; i < NUM_KEYS; i++)
    {
        Status = Insert(Keys[i], Keys[i] ^ 0xCAFEBABE);
        EXPECT(NT_SUCCESS(Status), "insert[%u] = 0x%x", i, (unsigned)Status);
    }

    Status = Walk(&W);
    EXPECT(NT_SUCCESS(Status), "walk = 0x%x", (unsigned)Status);
    EXPECT(W.Count == Base + NUM_KEYS, "all inserted (got %u)", W.Count - Base);
    EXPECT(W.Errors == 0, "sort invariant");

    /* Lookups round-trip. */
    for (i = 0; i < NUM_KEYS; i++)
    {
        ULONG V = 0, Len = 0;
        Status = Find(Keys[i], &V, &Len);
        EXPECT(NT_SUCCESS(Status), "find[%u] = 0x%x", i, (unsigned)Status);
        EXPECT(NT_SUCCESS(Status) && Len == sizeof(ULONG) && V == (Keys[i] ^ 0xCAFEBABE),
               "value round-trip [%u]: %08x len %u vs %08x", i, V, Len, Keys[i] ^ 0xCAFEBABE);
    }

    /* Lookup of a non-existent key fails cleanly. */
    {
        ULONG V, Len;
        Status = Find(0xDEADBEEF, &V, &Len);
        EXPECT(Status == STATUS_OBJECT_NAME_NOT_FOUND, "lookup-miss = 0x%x", (unsigned)Status);
    }

    /* Keys are unique; an update replaces the data of the one entry. */
    {
        ULONG Got = 0, Len = 0;
        Status = Insert(Keys[0], 0x12345678);
        EXPECT(Status == STATUS_OBJECT_NAME_COLLISION, "duplicate insert = 0x%x", (unsigned)Status);
        Status = Remove(Keys[0]);
        EXPECT(NT_SUCCESS(Status), "update: remove = 0x%x", (unsigned)Status);
        Status = Insert(Keys[0], 0xFEEDFACE);
        EXPECT(NT_SUCCESS(Status), "update: insert = 0x%x", (unsigned)Status);
        Status = Find(Keys[0], &Got, &Len);
        EXPECT(NT_SUCCESS(Status) && Got == 0xFEEDFACE, "update round-trip (%08x)", Got);
        Status = Walk(&W);
        EXPECT(NT_SUCCESS(Status) && W.Count == Base + NUM_KEYS && W.Errors == 0,
               "count unchanged after update (%u)", W.Count - Base);
    }

    EXPECT(NtfsFixtureCheck(&Fix, "after inserts") == 0, "volume consistent after inserts");

    /* Remove every key and verify only the formatter's records remain. */
    for (i = 0; i < NUM_KEYS; i++)
    {
        Status = Remove(Keys[i]);
        EXPECT(NT_SUCCESS(Status), "remove[%u] = 0x%x", i, (unsigned)Status);
    }
    Status = Walk(&W);
    EXPECT(NT_SUCCESS(Status) && W.Count == Base && W.Errors == 0,
           "empty of the test's keys after full delete (%u left)", W.Count - Base);

    /* Second remove reports NOT_FOUND. */
    Status = Remove(Keys[0]);
    EXPECT(Status == STATUS_OBJECT_NAME_NOT_FOUND, "double-remove = 0x%x", (unsigned)Status);

    free(Keys);
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_btree_collation_ulong.img";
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

    TestCollationComparator();
    TestInsertsAreSorted();

    Status = NtfsFixtureDismount(&Fix);
    EXPECT(NT_SUCCESS(Status), "dismount = 0x%x", (unsigned)Status);
    EXPECT(NtfsFixtureCheck(&Fix, "after dismount") == 0, "volume consistent after dismount");
    Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status), "remount = 0x%x", (unsigned)Status);
    if (NT_SUCCESS(Status))
    {
        WALK W;
        Status = Walk(&W);
        EXPECT(NT_SUCCESS(Status) && W.Count == 2 && W.Errors == 0,
               "remounted $Q holds the formatter's 2 records (%u)", W.Count);
        NtfsFixtureDismount(&Fix);
    }
    NtfsFixtureDetach(&Fix);

    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: ULONG-collation view index insert/find/update/remove (%d keys)\n", NUM_KEYS);
    return 0;
}
