/*
 * Hardlink lifecycle regression (the C:\msys64\tmp\hlt scenario).
 *
 * Builds, through the driver's FileLinkInformation path, the state that was
 * undeletable on-target: hard-link groups in ONE directory, with enough
 * links that the base records overflow into $ATTRIBUTE_LIST extension
 * records and the directory's $I30 index splits into INDX blocks:
 *
 *   group A: target 't'    + links l1..l23              (8.3-valid names)
 *   group B: target 'tgt2' + LongNameAliasNumber1..22   (long names)
 *   group C: target 'tc'   + PosixCaseName1..10         (case-sensitive requests)
 *
 * The volume is formatted by ntfslib's NtfsFormat (512-byte clusters, 1 KiB
 * records: spills and index splits come fast) and mounted by the driver.
 *
 * Assertions:
 *   - after EVERY link: on-disk LinkCount == number of non-DOS names, and a
 *     full name walk (base record + attribute-list children) agrees;
 *   - record-shape invariant: AttributeEnd marker sits at BytesInUse-8 and
 *     BytesInUse <= BytesPerFileRecord even at maximum fill;
 *   - every name is then deleted (open with DELETE, disposition, close) -
 *     the target's own name first - and every delete must succeed;
 *   - after EVERY delete: LinkCount decremented, the record freed after the
 *     last;
 *   - all names unresolvable afterwards;
 *   - ntfslib's checker finds the volume consistent at maximum fill and at
 *     the end.  The maximum-fill image is also left at IMG.full for the
 *     gate's chk_image post-check.
 */
#include <unistd.h>
#include <fcntl.h>

#include "hl_common.h"

typedef struct {
    const char *target;
    char links[32][40];
    int nlinks;
    BOOLEAN caseSensitive;
    ULONGLONG idx;
} GROUP;

static NTFS_FIXTURE Fix;

static int
CopyFile(const char *From, const char *To)
{
    char Buf[1 << 16];
    int In = open(From, O_RDONLY), Out = open(To, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    ssize_t n;
    int Ret = (In >= 0 && Out >= 0) ? 0 : -1;

    while (Ret == 0 && (n = read(In, Buf, sizeof(Buf))) > 0)
        if (write(Out, Buf, n) != n)
            Ret = -1;
    if (In >= 0) close(In);
    if (Out >= 0) close(Out);
    return Ret;
}

int main(int argc, char *argv[])
{
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_hardlink_groups.img";
    char full[512];
    GROUP groups[3];
    NTSTATUS Status;
    int gi, i;

    setbuf(stdout, NULL);
    memset(groups, 0, sizeof(groups));
    groups[0].target = "t";
    groups[0].nlinks = 23;
    for (i = 0; i < 23; i++) sprintf(groups[0].links[i], "l%d", i + 1);
    groups[1].target = "tgt2";
    groups[1].nlinks = 22;
    for (i = 0; i < 22; i++) sprintf(groups[1].links[i], "LongNameAliasNumber%d", i + 1);
    groups[2].target = "tc";
    groups[2].nlinks = 10;
    groups[2].caseSensitive = TRUE;
    for (i = 0; i < 10; i++) sprintf(groups[2].links[i], "PosixCaseName%d", i + 1);

    if (NtfsFixtureFormat(imgpath, 64ULL << 20, 512, 512, NULL) != 0)
    {
        fprintf(stderr, "NtfsFormat failed\n");
        return 2;
    }
    Status = NtfsFixtureAttach(&Fix, imgpath, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "mount failed 0x%x\n", (unsigned)Status);
        return 2;
    }

    /* ---- create phase ---- */
    printf("== create phase ==\n");
    for (gi = 0; gi < 3; gi++)
    {
        GROUP *g = &groups[gi];
        Fix.CaseSensitive = g->caseSensitive;
        Status = HlCreateFile(&Fix, "", g->target, &g->idx, NULL, 0);
        if (!NT_SUCCESS(Status))
        {
            printf("  FAIL: create target '%s' 0x%x\n", g->target, (unsigned)Status);
            return 2;
        }
        CHECK(HlLinkCount(&Fix, g->idx, NULL) == 1, "'%s': LinkCount after create != 1", g->target);
        for (i = 0; i < g->nlinks; i++)
        {
            ULONG expect = (ULONG)(i + 2);
            USHORT lc;
            ULONG walked;

            Status = HlAddLink(&Fix, "", g->target, g->links[i]);
            CHECK(NT_SUCCESS(Status), "link '%s' -> '%s' failed 0x%x", g->links[i], g->target,
                  (unsigned)Status);
            if (!NT_SUCCESS(Status))
                continue;
            lc = HlLinkCount(&Fix, g->idx, NULL);
            walked = HlCountNames(&Fix, g->idx, g->target);
            CHECK(lc == expect, "'%s' after link '%s': LinkCount=%u expected %u",
                  g->target, g->links[i], lc, expect);
            CHECK(walked == expect, "'%s' after link '%s': %u names on disk, expected %u",
                  g->target, g->links[i], walked, expect);
        }
        printf("  group '%s': %d links, LinkCount=%u names=%u\n", g->target, g->nlinks,
               HlLinkCount(&Fix, g->idx, NULL), HlCountNames(&Fix, g->idx, g->target));
    }
    Fix.CaseSensitive = FALSE;
    if (g_fail)
    {
        printf("FAIL: %d create-phase checks failed\n", g_fail);
        return 1;
    }

    /* Maximum-fill state: base records at/near capacity, attribute lists,
     * split directory index.  Checked here and left at IMG.full. */
    Status = NtfsFixtureDismount(&Fix);
    CHECK(NT_SUCCESS(Status), "dismount at maximum fill 0x%x", (unsigned)Status);
    CHECK(NtfsFixtureCheck(&Fix, "maximum fill") == 0, "volume consistent at maximum fill");
    snprintf(full, sizeof(full), "%s.full", imgpath);
    if (CopyFile(imgpath, full) != 0)
        printf("  (snapshot copy failed - external max-fill validation skipped)\n");
    Status = NtfsFixtureMount(&Fix);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "remount failed 0x%x\n", (unsigned)Status);
        return 1;
    }

    /* ---- delete phase ---- */
    printf("== delete phase ==\n");
    for (gi = 0; gi < 3; gi++)
    {
        GROUP *g = &groups[gi];
        int remaining = g->nlinks + 1;

        Fix.CaseSensitive = g->caseSensitive;
        /* the target's own name FIRST (the hlt log showed the delete of 't'
         * itself failing), then the links */
        for (i = -1; i < g->nlinks; i++)
        {
            const char *nm = (i < 0) ? g->target : g->links[i];
            USHORT lc, flags = 0;

            Status = HlDeleteName(&Fix, "", nm);
            CHECK(NT_SUCCESS(Status), "delete '%s' failed 0x%x", nm, (unsigned)Status);
            if (!NT_SUCCESS(Status))
                continue;
            remaining--;
            lc = HlLinkCount(&Fix, g->idx, &flags);
            if (remaining > 0)
            {
                CHECK((flags & HL_FRH_IN_USE) != 0, "'%s': record freed too early", nm);
                CHECK(lc == (USHORT)remaining, "after delete '%s': LinkCount=%u expected %u",
                      nm, lc, remaining);
                CHECK(HlCountNames(&Fix, g->idx, nm) == (ULONG)remaining,
                      "after delete '%s': name walk != %u", nm, remaining);
            }
            else
            {
                /* The record is free.  (Its LinkCount is not checked: a freed
                 * record keeps its attributes, here the last $FILE_NAME, and
                 * nothing reads the count of a free record.) */
                CHECK((flags & HL_FRH_IN_USE) == 0, "'%s': record still in use after last-name delete", nm);
                (void)lc;
            }
        }
    }
    Fix.CaseSensitive = FALSE;

    /* ---- verify: nothing resolvable ---- */
    for (gi = 0; gi < 3; gi++)
    {
        GROUP *g = &groups[gi];
        for (i = -1; i < g->nlinks; i++)
        {
            const char *nm = (i < 0) ? g->target : g->links[i];
            Status = HlOpenName(&Fix, "", nm, NULL);
            CHECK(Status == STATUS_OBJECT_NAME_NOT_FOUND, "'%s' still resolvable after delete (0x%x)",
                  nm, (unsigned)Status);
        }
    }

    Status = NtfsFixtureDismount(&Fix);
    CHECK(NT_SUCCESS(Status), "final dismount 0x%x", (unsigned)Status);
    CHECK(NtfsFixtureCheck(&Fix, "after deletes") == 0, "volume consistent after deletes");
    NtfsFixtureDetach(&Fix);

    if (g_fail)
    {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: hardlink group lifecycle (create/LinkCount/delete) clean\n");
    return 0;
}
