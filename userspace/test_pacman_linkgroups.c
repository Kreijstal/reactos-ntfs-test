/*
 * Repro/regression for the pacman tzdata hard-link failure family (Bug 3 of
 * the hl2 investigation) plus the readdir-order delete lifecycle (Bug 1).
 *
 * pacman's pattern that the plain 40+40 test misses: many link GROUPS whose
 * target files carry a few hundred bytes of DATA.  A ~700-byte resident
 * $DATA leaves the 1KB base record too full for a second $FILE_NAME, so the
 * FIRST hard link already needs the spill path - and the spill path used to
 * fail with STATUS_DISK_FULL because
 *   - creating the $ATTRIBUTE_LIST needs more room than the record has, and
 *   - NtfsEvictOneBaseFileName refused to evict the LAST base $FILE_NAME.
 *
 * Also covers Bug 1's producer end-to-end: names whose $FILE_NAMEs live only
 * in attribute-list children must remain STAT-able/OPEN-able
 * (GetBestFileNameFromRecord must follow the $ATTRIBUTE_LIST) and deletable
 * in readdir (collation) order.
 */
#include "hl_common.h"

#define MAX_ENUM 512

static NTFS_FIXTURE Fix;

/* Resident data for the targets: a recognizable pattern. */
static UCHAR g_Data[1024];

/* stat(): open by name; 0 when it opens. */
static int
StatName(PNTFS_FIXTURE F, const char *Name)
{
    NTSTATUS Status = HlOpenName(F, "", Name, NULL);
    return NT_SUCCESS(Status) ? 0 : (int)Status;
}

int main(int argc, char *argv[])
{
    NTSTATUS Status;
    const char *imgpath = (argc >= 2) ? argv[1] : "/tmp/test_pacman_linkgroups.img";
    int i, gi;

    /* Bug-3 shape: several link groups; targets have RESIDENT data of
     * varying size (700 bytes ~= the tzdata case: base record too full for a
     * second $FILE_NAME the moment the first hard link arrives). */
    enum { NGROUPS = 6, NLINKS = 22 };
    static const ULONG DataSizes[NGROUPS] = { 700, 640, 512, 320, 128, 0 };
    static char targets[NGROUPS][64];
    static char links[NGROUPS][NLINKS][64];
    static ULONGLONG gidx[NGROUPS];

    /* Bug-1 shape: one target, 40 short + 40 long links, all in one dir. */
    enum { HLT = 40 };
    static char hl_names[1 + 2 * HLT][64];
    ULONGLONG hidx = 0;

    setbuf(stdout, NULL);
    for (i = 0; i < (int)sizeof(g_Data); i++)
        g_Data[i] = (UCHAR)(0x20 + i % 0x5F);

    for (gi = 0; gi < NGROUPS; gi++) {
        sprintf(targets[gi], "Zone%d", gi);           /* 8.3-legal, ns=3 */
        for (i = 0; i < NLINKS; i++) {
            if (i < NLINKS / 2)
                sprintf(links[gi][i], "Zn%d_%d", gi, i + 1);          /* short */
            else
                sprintf(links[gi][i], "Zone%dLongAliasName%d", gi, i + 1); /* long */
        }
    }

    strcpy(hl_names[0], "t");
    for (i = 0; i < HLT; i++) sprintf(hl_names[1 + i], "l%d", i + 1);
    for (i = 0; i < HLT; i++) sprintf(hl_names[1 + HLT + i], "VeryLongHardLinkAliasName%d", i + 1);

    if (NtfsFixtureFormat(imgpath, 64ULL << 20, 512, 4096, NULL) != 0)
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

    /* ===================== Bug-3: pacman link groups ===================== */
    printf("== pacman-shape create phase (%u groups x %u links, data-carrying targets) ==\n",
           (unsigned)NGROUPS, (unsigned)NLINKS);
    for (gi = 0; gi < NGROUPS; gi++) {
        Status = HlCreateFile(&Fix, "", targets[gi], &gidx[gi], g_Data, DataSizes[gi]);
        if (!NT_SUCCESS(Status)) {
            printf("  FAIL: create '%s' (%lu bytes) 0x%x\n", targets[gi],
                   (unsigned long)DataSizes[gi], (unsigned)Status);
            g_fail++;
            continue;
        }

        for (i = 0; i < NLINKS; i++) {
            ULONG expect = (ULONG)(i + 2);
            USHORT lc;

            Status = HlAddLink(&Fix, "", targets[gi], links[gi][i]);
            CHECK(NT_SUCCESS(Status), "link '%s' -> '%s' (data=%lu) failed 0x%x",
                  links[gi][i], targets[gi], (unsigned long)DataSizes[gi], (unsigned)Status);
            if (!NT_SUCCESS(Status)) break;

            lc = HlLinkCount(&Fix, gidx[gi], NULL);
            CHECK(lc == expect, "'%s' after link '%s': LinkCount=%u expected %u",
                  targets[gi], links[gi][i], lc, expect);
            CHECK(HlCountNames(&Fix, gidx[gi], targets[gi]) == expect,
                  "'%s' after link '%s': name walk != %u", targets[gi], links[gi][i], expect);

            /* every name of the group must remain stat-able (pacman's
             * "could not get file information" regression) */
            {
                int sr = StatName(&Fix, targets[gi]);
                CHECK(sr == 0, "stat '%s' after link '%s' -> %d", targets[gi], links[gi][i], sr);
                sr = StatName(&Fix, links[gi][i]);
                CHECK(sr == 0, "stat new link '%s' -> %d", links[gi][i], sr);
            }
        }
        printf("  group '%s' (data=%lu): LinkCount=%u names=%u\n",
               targets[gi], (unsigned long)DataSizes[gi],
               HlLinkCount(&Fix, gidx[gi], NULL), HlCountNames(&Fix, gidx[gi], targets[gi]));
    }

    if (g_fail) { printf("FAIL: %d create-phase checks failed\n", g_fail); return 1; }

    /* ================= Bug-1: hl2 lifecycle in readdir order ============= */
    printf("== hl2-shape phase: t + %u short + %u long, delete in readdir order ==\n",
           (unsigned)HLT, (unsigned)HLT);
    Status = HlCreateFile(&Fix, "", "t", &hidx, g_Data, 3);
    if (!NT_SUCCESS(Status)) { printf("  FAIL: create 't' 0x%x\n", (unsigned)Status); return 1; }
    for (i = 1; i < 1 + 2 * HLT; i++) {
        Status = HlAddLink(&Fix, "", "t", hl_names[i]);
        CHECK(NT_SUCCESS(Status), "link '%s' failed 0x%x", hl_names[i], (unsigned)Status);
    }
    CHECK(HlLinkCount(&Fix, hidx, NULL) == 1 + 2 * HLT,
          "hl2 target LinkCount=%u expected %u", HlLinkCount(&Fix, hidx, NULL), 1 + 2 * HLT);

    if (g_fail) { printf("FAIL: %d hl2 create checks failed\n", g_fail); return 1; }

    /* rm -rf: readdir the whole directory once, then unlink in that order */
    {
        static char order[MAX_ENUM][64];
        static const char *hl_prefixes[] = { "t", "l", "VeryLongHardLinkAliasName" };
        int n, remaining;

        n = HlEnumDir(&Fix, "", order, MAX_ENUM, hl_prefixes, 3);
        CHECK(n == 1 + 2 * HLT, "readdir found %d hl2 names, expected %u", n, 1 + 2 * HLT);
        if (n < 0) return 1;

        remaining = n;
        for (i = 0; i < n; i++) {
            USHORT lc, flags = 0;
            int j;

            Status = HlDeleteName(&Fix, "", order[i]);
            CHECK(NT_SUCCESS(Status), "unlink '%s' (step %d) failed 0x%x",
                  order[i], i, (unsigned)Status);
            if (!NT_SUCCESS(Status)) continue;
            remaining--;

            lc = HlLinkCount(&Fix, hidx, &flags);
            if (remaining > 0) {
                CHECK((flags & HL_FRH_IN_USE) != 0, "record freed early at step %d", i);
                CHECK(lc == (USHORT)remaining, "step %d: LinkCount=%u expected %d",
                      i, lc, remaining);
                CHECK(HlCountNames(&Fix, hidx, order[i]) == (ULONG)remaining,
                      "step %d: on-disk names != %d", i, remaining);

                /* index entries == remaining names, and EVERY remaining name
                 * must still be openable (the hl2 dangling-entry bug) */
                {
                    static char now[MAX_ENUM][64];
                    int m = HlEnumDir(&Fix, "", now, MAX_ENUM, hl_prefixes, 3);
                    CHECK(m == remaining, "step %d: %d index entries, %d names remain",
                          i, m, remaining);
                    for (j = 0; j < m; j++) {
                        int sr = StatName(&Fix, now[j]);
                        CHECK(sr == 0, "step %d: remaining '%s' not openable (%d)",
                              i, now[j], sr);
                        if (sr != 0) { i = n; break; }  /* fail fast, avoid 40x spam */
                    }
                }
            } else {
                CHECK((flags & HL_FRH_IN_USE) == 0, "record still in use after last unlink");
            }
        }
    }

    /* ============ Bug-3 delete phase: everything, readdir order ========== */
    if (g_fail == 0) {
        static char order[MAX_ENUM][64];
        static const char *pfx[] = { "Zone", "Zn" };
        int n;

        printf("== pacman-shape delete phase ==\n");
        n = HlEnumDir(&Fix, "", order, MAX_ENUM, pfx, 2);
        CHECK(n == NGROUPS * (1 + NLINKS), "readdir found %d group names, expected %u",
              n, (unsigned)(NGROUPS * (1 + NLINKS)));
        for (i = 0; i < n; i++) {
            Status = HlDeleteName(&Fix, "", order[i]);
            CHECK(NT_SUCCESS(Status), "unlink '%s' failed 0x%x", order[i], (unsigned)Status);
        }
        for (gi = 0; gi < NGROUPS; gi++) {
            USHORT flags = 0;
            HlLinkCount(&Fix, gidx[gi], &flags);
            CHECK((flags & HL_FRH_IN_USE) == 0, "group '%s' record still in use", targets[gi]);
        }
    }

    Status = NtfsFixtureDismount(&Fix);
    CHECK(NT_SUCCESS(Status), "final dismount 0x%x", (unsigned)Status);
    CHECK(NtfsFixtureCheck(&Fix, "after pacman lifecycle") == 0, "volume consistent");
    NtfsFixtureDetach(&Fix);

    if (g_fail) {
        printf("FAIL: %d check(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: pacman link groups + hl2 readdir-order lifecycle clean\n");
    return 0;
}
