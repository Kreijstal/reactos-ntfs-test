/*
 * Repro/regression for the on-target "spilled-hardlink files are UNDELETABLE"
 * bug (NtfsCleanupFile logged c0000034 for every name in C:\msys64\tmp\hlt).
 *
 * Mounts the REAL partition image captured from the failing ReactOS install
 * (/tmp/hlt_part1.img) with the driver and deletes every name the way a user
 * does (open with DELETE, FileDispositionInformation, cleanup + close).  All
 * writes go to the fixture's in-memory copy-on-write overlay, so the
 * pristine image is never modified and runs are repeatable.
 *
 * Directory: \msys64\tmp\hlt
 *   record 34834: target 't' + links l1..l23   (ns=3, all links spilled)
 *   record 34858: target 'tgt2' + LongNameAliasNumber1..22 (ns=0 POSIX spill)
 *
 * Expected (Windows semantics): every one of the 47 deletes succeeds, the
 * directory ends up empty, both records end up freed (FRH_IN_USE clear).
 */
#include <unistd.h>

#include "hl_common.h"

static const char *g_dir = "\\msys64\\tmp\\hlt";
static NTFS_FIXTURE Fix;

int main(int argc, char *argv[])
{
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/hlt_part1.img";
    char names[47][40];
    char left[64][64];
    static const char *all[] = { "" };
    ULONGLONG Idx;
    NTSTATUS Status;
    int i, n = 0, m;

    setbuf(stdout, NULL);
    /* the 47 victim names, same set as the on-target repro */
    strcpy(names[n++], "t");
    for (i = 1; i <= 23; i++) sprintf(names[n++], "l%d", i);
    strcpy(names[n++], "tgt2");
    for (i = 1; i <= 22; i++) sprintf(names[n++], "LongNameAliasNumber%d", i);

    if (access(imgpath, R_OK) != 0)
    {
        /* The captured evidence image is optional: without it there is
         * nothing to verify, so skip (exit 0) instead of failing. */
        printf("SKIP: evidence image %s not available; nothing to verify\n", imgpath);
        return 0;
    }
    Status = NtfsFixtureAttach(&Fix, imgpath, 0, 0, 512, FALSE, TRUE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "mount failed 0x%x\n", (unsigned)Status);
        return 1;
    }
    printf("volume: cluster=%u frs=%u\n", Fix.Vcb->NtfsInfo.BytesPerCluster,
           Fix.Vcb->NtfsInfo.BytesPerFileRecord);
    CHECK(!(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY), "evidence volume mounted read-only");

    /* --- the parent directory and both base records before any delete --- */
    Status = HlOpenName(&Fix, "", g_dir + 1, &Idx);
    printf("lookup parent '%s': 0x%x mft=%llu\n", g_dir, (unsigned)Status, (unsigned long long)Idx);
    CHECK(NT_SUCCESS(Status), "parent lookup failed 0x%x", (unsigned)Status);
    for (i = 0; i < n; i++)
    {
        if (strcmp(names[i], "t") != 0 && strcmp(names[i], "tgt2") != 0)
            continue;
        Status = HlOpenName(&Fix, g_dir, names[i], &Idx);
        if (NT_SUCCESS(Status))
            printf("record for '%s': mft=%llu LinkCount=%u\n", names[i], (unsigned long long)Idx,
                   HlLinkCount(&Fix, Idx, NULL));
        else
            printf("lookup '%s' failed 0x%x\n", names[i], (unsigned)Status);
    }

    /* --- the actual repro: delete every name --- */
    {
        int deleted = 0;
        for (i = 0; i < n; i++)
        {
            Status = HlDeleteName(&Fix, g_dir, names[i]);
            if (!NT_SUCCESS(Status))
            {
                printf("  DELETE '%s\\%s' failed 0x%x\n", g_dir, names[i], (unsigned)Status);
                g_fail++;
            }
            else
                deleted++;
        }
        printf("deleted %d/%d names\n", deleted, n);
    }

    /* --- verify: every name gone, directory empty --- */
    for (i = 0; i < n; i++)
    {
        Status = HlOpenName(&Fix, g_dir, names[i], NULL);
        CHECK(Status == STATUS_OBJECT_NAME_NOT_FOUND, "'%s\\%s' still resolvable after delete (0x%x)",
              g_dir, names[i], (unsigned)Status);
    }
    m = HlEnumDir(&Fix, g_dir, left, 64, all, 1);
    for (i = 0; i < m && i < 64; i++)
        if (strcmp(left[i], ".") != 0 && strcmp(left[i], "..") != 0)
        {
            CHECK(0, "directory not empty after all deletes: '%s'", left[i]);
        }
    CHECK(m >= 0, "directory enumerable after deletes");
    CHECK(NtfsFixtureDismount(&Fix) == STATUS_SUCCESS, "dismount");
    CHECK(NtfsFixtureCheck(&Fix, "after deletes") == 0, "volume consistent after deletes");
    NtfsFixtureDetach(&Fix);

    if (g_fail)
    {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: all 47 hlt names deleted, directory empty\n");
    return 0;
}
