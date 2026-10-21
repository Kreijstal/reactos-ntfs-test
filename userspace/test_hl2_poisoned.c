/*
 * Regression on the REAL captured hl2 evidence image (/tmp/hl2_part.img):
 * C:\msys64\tmp\hl2 holds 40 POSIX-namespace hard-link names
 * (VeryLongHardLinkAliasName1..40) whose $FILE_NAMEs ALL live in
 * $ATTRIBUTE_LIST child records - the base record (MFT 34834, links=40)
 * carries no $FILE_NAME at all.  That state is legal NTFS, but the driver
 * used to treat the names as nonexistent:
 *   - open/stat by name returned STATUS_OBJECT_NAME_NOT_FOUND (dangling-dir
 *     symptom; GetBestFileNameFromRecord searched the base record only), and
 *   - user-mode rm -rf of the directory crashed while chewing on the
 *     resulting inconsistency (readdir shows names that cannot be opened).
 *
 * Asserts:
 *   1. enumeration of the directory is well-formed and yields exactly the 40
 *      names, every entry structurally valid (the NtQueryDirectoryFile
 *      feed);
 *   2. every enumerated name is openable: index lookup succeeds AND the
 *      FCB-creation name fetch (GetBestFileNameFromRecord with a spill
 *      buffer) produces a $FILE_NAME;
 *   3. rm's exact sequence - readdir once, then unlink each name in that
 *      order - drains the directory; the record is freed at the end.
 *
 * The image is mounted by the driver; it stays read-only, all writes go to
 * the fixture's in-memory copy-on-write overlay.  Names are enumerated,
 * opened and unlinked through the driver's dispatch routines.
 */
#include <unistd.h>

#include "hl_common.h"

#define MAX_ENUM 128

static const char *g_dir = "\\msys64\\tmp\\hl2";
static NTFS_FIXTURE Fix;

int main(int argc, char *argv[])
{
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/hl2_part.img";
    static char names[MAX_ENUM][64];
    static const char *all[] = { "" };
    ULONGLONG DirIdx = 0, FileIdx = 0;
    NTSTATUS Status;
    int i, n, real;

    setbuf(stdout, NULL);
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
        return 2;
    }

    /* resolve the poisoned directory */
    Status = HlOpenName(&Fix, "", g_dir + 1, &DirIdx);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "dir lookup failed 0x%x\n", (unsigned)Status);
        return 2;
    }
    printf("dir '%s' = MFT %llu\n", g_dir, (unsigned long long)DirIdx);

    /* 1. enumeration: well-formed, exactly the 40 names */
    n = HlEnumDir(&Fix, g_dir, names, MAX_ENUM, all, 1);
    real = 0;
    for (i = 0; i < n && i < MAX_ENUM; i++)
    {
        if (!strcmp(names[i], ".") || !strcmp(names[i], ".."))
            continue;
        CHECK(strncmp(names[i], "VeryLongHardLinkAliasName", 25) == 0, "unexpected entry '%s'", names[i]);
        strcpy(names[real++], names[i]);
    }
    printf("enumeration: %d entries\n", real);
    CHECK(real == 40, "expected 40 index entries, got %d", real);

    /* 2. every enumerated name must be openable/stat-able */
    for (i = 0; i < real; i++)
    {
        ULONGLONG Idx = 0;
        Status = HlOpenName(&Fix, g_dir, names[i], &Idx);
        CHECK(NT_SUCCESS(Status), "'%s' not openable (0x%x)", names[i], (unsigned)Status);
        if (NT_SUCCESS(Status))
            FileIdx = Idx;
        if (i > 0 && !NT_SUCCESS(Status) && g_fail > 3) { printf("  (...)\n"); break; }
    }
    /* record identity + LinkCount sanity */
    if (FileIdx != 0)
        CHECK(HlLinkCount(&Fix, FileIdx, NULL) == 40, "LinkCount=%u expected 40",
              HlLinkCount(&Fix, FileIdx, NULL));
    if (g_fail) { printf("FAIL: %d check(s) failed (pre-delete)\n", g_fail); return 1; }

    /* 3. rm -rf semantics: unlink every name in readdir order */
    for (i = 0; i < real; i++)
    {
        Status = HlDeleteName(&Fix, g_dir, names[i]);
        CHECK(NT_SUCCESS(Status), "unlink '%s' failed 0x%x", names[i], (unsigned)Status);
        if (!NT_SUCCESS(Status)) break;
    }
    /* directory drained, record freed */
    {
        int m = HlEnumDir(&Fix, g_dir, names, MAX_ENUM, all, 1), left = 0;
        for (i = 0; i < m && i < MAX_ENUM; i++)
            if (strcmp(names[i], ".") && strcmp(names[i], ".."))
                left++;
        CHECK(m >= 0 && left == 0, "%d entries remain after rm", left);
    }
    if (FileIdx != 0)
    {
        USHORT Flags = 0;
        HlLinkCount(&Fix, FileIdx, &Flags);
        CHECK((Flags & HL_FRH_IN_USE) == 0, "record %llu still in use after rm", (unsigned long long)FileIdx);
    }
    CHECK(NtfsFixtureDismount(&Fix) == STATUS_SUCCESS, "dismount");
    CHECK(NtfsFixtureCheck(&Fix, "after rm") == 0, "volume consistent after rm");
    NtfsFixtureDetach(&Fix);

    if (g_fail)
    {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: poisoned hl2 dir enumerates well-formed, all names openable, rm drains it\n");
    return 0;
}
