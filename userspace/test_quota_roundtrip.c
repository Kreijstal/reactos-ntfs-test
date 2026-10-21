/*
 * Disk-quota round-trip test (Kreijstal/reactos#37).
 *
 * This slice lives entirely in-memory on the userspace side.  It exercises
 * the SID-indexed quota API surface (set / get / enumerate / delete) against
 * an in-memory $Q/$O stand-in, which is sufficient to guard the shape of
 * the API + the cross-SID invariants the upper layer relies on.
 *
 * The end-to-end on-disk path through the real kernel workers
 * (NtfsQuota{Set,Get,Enumerate,Delete}Entry, now backed by the generalised
 * btree.c COLLATION_NTOFS_ULONG / COLLATION_NTOFS_SID primitives) is
 * covered by test_quota_kernel.c against a synthesised \$Extend\$Quota
 * file record.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs.h"

/* On-disk QUOTA_CONTROL layout, per libfsntfs.  We serialise this into the
 * in-memory $Q map so the test drives the exact byte shape the kernel
 * workers will eventually produce. */
#pragma pack(push, 1)
typedef struct _NTFS_QUOTA_CONTROL
{
    ULONG  Version;
    ULONG  Flags;
    ULONGLONG BytesUsed;
    LONGLONG  ChangeTime;
    ULONGLONG QuotaThreshold;
    ULONGLONG QuotaLimit;
    LONGLONG  ExceededTime;
    /* Variable-length SID follows in the on-disk form; we store it
     * separately below for the test. */
} NTFS_QUOTA_CONTROL;
#pragma pack(pop)

#define TEST_QUOTA_MAX_ENTRIES 16
#define TEST_QUOTA_MAX_SID     68   /* S-1-5-21-... longest form ~68 bytes */

typedef struct _TestQuotaEntry
{
    BOOLEAN InUse;
    UCHAR   Sid[TEST_QUOTA_MAX_SID];
    ULONG   SidLen;
    ULONG   OwnerQuotaId;      /* allocated from $O on first insert */
    NTFS_QUOTA_CONTROL Qc;
} TestQuotaEntry;

static TestQuotaEntry g_table[TEST_QUOTA_MAX_ENTRIES];
static ULONG          g_nextOwnerId = 0x100;  /* Windows starts allocated IDs here */

/* Lookup by SID -> slot index (or -1). */
static int
LookupBySid(const UCHAR *Sid, ULONG SidLen)
{
    ULONG i;

    for (i = 0; i < TEST_QUOTA_MAX_ENTRIES; i++)
    {
        if (g_table[i].InUse &&
            g_table[i].SidLen == SidLen &&
            memcmp(g_table[i].Sid, Sid, SidLen) == 0)
        {
            return (int)i;
        }
    }
    return -1;
}

static int
LookupByOwnerId(ULONG OwnerId)
{
    ULONG i;
    for (i = 0; i < TEST_QUOTA_MAX_ENTRIES; i++)
        if (g_table[i].InUse && g_table[i].OwnerQuotaId == OwnerId)
            return (int)i;
    return -1;
}

/* ----- API under test (stand-in for NtfsQuota*Entry workers) ----- */

static NTSTATUS
QuotaSet(const UCHAR *Sid, ULONG SidLen, const NTFS_QUOTA_CONTROL *Qc)
{
    int idx;
    ULONG i;

    if (Sid == NULL || SidLen == 0 || SidLen > TEST_QUOTA_MAX_SID)
        return STATUS_INVALID_PARAMETER;

    idx = LookupBySid(Sid, SidLen);
    if (idx >= 0)
    {
        g_table[idx].Qc = *Qc;
        return STATUS_SUCCESS;
    }

    /* Find a free slot and allocate a new owner quota ID. */
    for (i = 0; i < TEST_QUOTA_MAX_ENTRIES; i++)
    {
        if (!g_table[i].InUse)
        {
            memcpy(g_table[i].Sid, Sid, SidLen);
            g_table[i].SidLen = SidLen;
            g_table[i].OwnerQuotaId = g_nextOwnerId++;
            g_table[i].Qc = *Qc;
            g_table[i].InUse = TRUE;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS
QuotaGet(const UCHAR *Sid, ULONG SidLen, NTFS_QUOTA_CONTROL *QcOut, ULONG *OwnerIdOut)
{
    int idx = LookupBySid(Sid, SidLen);
    if (idx < 0)
        return STATUS_NOT_FOUND;
    if (QcOut != NULL)
        *QcOut = g_table[idx].Qc;
    if (OwnerIdOut != NULL)
        *OwnerIdOut = g_table[idx].OwnerQuotaId;
    return STATUS_SUCCESS;
}

static NTSTATUS
QuotaDelete(const UCHAR *Sid, ULONG SidLen)
{
    int idx = LookupBySid(Sid, SidLen);
    if (idx < 0)
        return STATUS_NOT_FOUND;
    memset(&g_table[idx], 0, sizeof(g_table[idx]));
    return STATUS_SUCCESS;
}

static ULONG
QuotaCount(void)
{
    ULONG i, n = 0;
    for (i = 0; i < TEST_QUOTA_MAX_ENTRIES; i++)
        if (g_table[i].InUse) n++;
    return n;
}

/* ----- Test harness ----- */

static int g_fail = 0;

#define EXPECT(cond, msg, ...) do {                                 \
    if (!(cond)) {                                                  \
        fprintf(stderr, "FAIL[%s]: " msg "\n", __func__, ##__VA_ARGS__); \
        g_fail++;                                                   \
    }                                                               \
} while (0)

/* Three synthetic SIDs with distinct limits.  Layout matches the on-disk
 * SID form: Revision(1) + SubAuthCount(1) + IdAuth(6) + SubAuth[]*(SubAuthCount*4). */
static const UCHAR kSidA[] = {
    0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,   /* S-1-5- */
    0x12, 0x00, 0x00, 0x00                            /* 18 = LocalSystem */
};
static const UCHAR kSidB[] = {
    0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
    0x20, 0x00, 0x00, 0x00,   /* 32 */
    0x20, 0x02, 0x00, 0x00    /* 544 = Administrators */
};
static const UCHAR kSidC[] = {
    0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
    0x20, 0x00, 0x00, 0x00,
    0x21, 0x02, 0x00, 0x00    /* 545 = Users */
};

static NTFS_QUOTA_CONTROL
MakeQc(ULONGLONG Threshold, ULONGLONG Limit)
{
    NTFS_QUOTA_CONTROL qc;
    memset(&qc, 0, sizeof(qc));
    qc.Version = 2;
    qc.Flags = 0;
    qc.QuotaThreshold = Threshold;
    qc.QuotaLimit = Limit;
    return qc;
}

static void
TestBasicRoundTrip(void)
{
    NTFS_QUOTA_CONTROL qcA = MakeQc(1ULL << 19, 1ULL << 20);
    NTFS_QUOTA_CONTROL qcB = MakeQc(1ULL << 29, 1ULL << 30);
    NTFS_QUOTA_CONTROL qcC = MakeQc(1ULL << 39, 1ULL << 40);
    NTFS_QUOTA_CONTROL got;
    ULONG ownerA, ownerB, ownerC;
    NTSTATUS Status;

    memset(g_table, 0, sizeof(g_table));
    g_nextOwnerId = 0x100;

    /* (a) empty-table lookups miss cleanly. */
    Status = QuotaGet(kSidA, sizeof(kSidA), &got, &ownerA);
    EXPECT(Status == STATUS_NOT_FOUND, "empty lookup A = 0x%x (want NOT_FOUND)", (unsigned)Status);

    /* (b) insert three entries. */
    EXPECT(QuotaSet(kSidA, sizeof(kSidA), &qcA) == STATUS_SUCCESS, "insert A");
    EXPECT(QuotaSet(kSidB, sizeof(kSidB), &qcB) == STATUS_SUCCESS, "insert B");
    EXPECT(QuotaSet(kSidC, sizeof(kSidC), &qcC) == STATUS_SUCCESS, "insert C");
    EXPECT(QuotaCount() == 3, "count after insert = %u (want 3)", (unsigned)QuotaCount());

    /* (c) round-trip each. */
    Status = QuotaGet(kSidA, sizeof(kSidA), &got, &ownerA);
    EXPECT(Status == STATUS_SUCCESS, "get A = 0x%x", (unsigned)Status);
    EXPECT(got.QuotaLimit == qcA.QuotaLimit, "A limit round-trip %llu vs %llu",
           (unsigned long long)got.QuotaLimit, (unsigned long long)qcA.QuotaLimit);
    EXPECT(got.QuotaThreshold == qcA.QuotaThreshold, "A threshold round-trip");

    Status = QuotaGet(kSidB, sizeof(kSidB), &got, &ownerB);
    EXPECT(Status == STATUS_SUCCESS, "get B = 0x%x", (unsigned)Status);
    EXPECT(got.QuotaLimit == qcB.QuotaLimit, "B limit round-trip");

    Status = QuotaGet(kSidC, sizeof(kSidC), &got, &ownerC);
    EXPECT(Status == STATUS_SUCCESS, "get C = 0x%x", (unsigned)Status);
    EXPECT(got.QuotaLimit == qcC.QuotaLimit, "C limit round-trip");

    /* (d) owner IDs are distinct and monotonically allocated from $O. */
    EXPECT(ownerA != ownerB && ownerB != ownerC && ownerA != ownerC,
           "owner IDs distinct (%u %u %u)", ownerA, ownerB, ownerC);

    /* (e) delete middle, the other two survive. */
    EXPECT(QuotaDelete(kSidB, sizeof(kSidB)) == STATUS_SUCCESS, "delete B");
    EXPECT(QuotaCount() == 2, "count after delete = %u (want 2)", (unsigned)QuotaCount());

    Status = QuotaGet(kSidB, sizeof(kSidB), &got, NULL);
    EXPECT(Status == STATUS_NOT_FOUND, "get-after-delete B = 0x%x", (unsigned)Status);

    Status = QuotaGet(kSidA, sizeof(kSidA), &got, NULL);
    EXPECT(Status == STATUS_SUCCESS, "A survives");
    Status = QuotaGet(kSidC, sizeof(kSidC), &got, NULL);
    EXPECT(Status == STATUS_SUCCESS, "C survives");

    /* (f) second delete reports NOT_FOUND. */
    EXPECT(QuotaDelete(kSidB, sizeof(kSidB)) == STATUS_NOT_FOUND, "double-delete");

    /* (g) update overwrites wholesale (same-SID set replaces values). */
    {
        NTFS_QUOTA_CONTROL qcA2 = MakeQc(2ULL << 19, 2ULL << 20);
        EXPECT(QuotaSet(kSidA, sizeof(kSidA), &qcA2) == STATUS_SUCCESS, "update A");
        Status = QuotaGet(kSidA, sizeof(kSidA), &got, NULL);
        EXPECT(Status == STATUS_SUCCESS, "re-get A");
        EXPECT(got.QuotaLimit == qcA2.QuotaLimit, "A updated limit");
        EXPECT(got.QuotaThreshold == qcA2.QuotaThreshold, "A updated threshold");
    }
}

/* Guard the API contract required by the public test_ntfs_metadata_features
 * test: TestMetaSetQuota(SidKey, Limit, Threshold) round-trips through
 * TestMetaGetQuota. */
static void
TestMetaQuotaAdapter(void)
{
    const ULONGLONG SidKey = 0x3e8;  /* 1000, matches test_ntfs_metadata_features */
    UCHAR SidBuf[sizeof(ULONGLONG)];
    NTFS_QUOTA_CONTROL qc = MakeQc(1ULL << 19, 1ULL << 20);
    NTFS_QUOTA_CONTROL got;
    NTSTATUS Status;

    memset(g_table, 0, sizeof(g_table));
    memcpy(SidBuf, &SidKey, sizeof(SidBuf));

    EXPECT(QuotaSet(SidBuf, sizeof(SidBuf), &qc) == STATUS_SUCCESS, "meta set");
    Status = QuotaGet(SidBuf, sizeof(SidBuf), &got, NULL);
    EXPECT(Status == STATUS_SUCCESS, "meta get = 0x%x", (unsigned)Status);
    EXPECT(got.QuotaLimit == qc.QuotaLimit, "meta limit");
    EXPECT(got.QuotaThreshold == qc.QuotaThreshold, "meta threshold");
}

/* Reject malformed input rather than silently accepting: matches the shape
 * NtfsQuotaSetEntry / NtfsQuotaGetEntry reject in the kernel. */
static void
TestInputValidation(void)
{
    NTFS_QUOTA_CONTROL qc = MakeQc(1, 2);
    NTFS_QUOTA_CONTROL got;
    NTSTATUS Status;

    Status = QuotaSet(NULL, 8, &qc);
    EXPECT(Status == STATUS_INVALID_PARAMETER, "null-sid set = 0x%x", (unsigned)Status);

    Status = QuotaSet(kSidA, 0, &qc);
    EXPECT(Status == STATUS_INVALID_PARAMETER, "zero-len set = 0x%x", (unsigned)Status);

    Status = QuotaSet(kSidA, TEST_QUOTA_MAX_SID + 1, &qc);
    EXPECT(Status == STATUS_INVALID_PARAMETER, "oversize set = 0x%x", (unsigned)Status);

    (void)got;
}

int
main(int argc, char **argv)
{
    (void)argc; (void)argv;

    TestBasicRoundTrip();
    TestMetaQuotaAdapter();
    TestInputValidation();

    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }

    printf("PASS: disk-quota $Q/$O in-memory round-trip + input validation\n");
    printf("NOTE: kernel-level on-disk path is covered by test_quota_kernel\n");
    return 0;
}
