/*
 * The $LogFile mount gate: restart-page versions, cleanliness and copies.
 *
 * On a volume formatted by ntfslib's NtfsFormat, the two restart pages of
 * $LogFile are replaced (offline, raw) by pages built with the driver's own
 * writer (NtfsLfsBuildRestartPage, lfs.c), with the version stamped at the
 * header offsets the parser reads (MinorVersion 0x1A, MajorVersion 0x1C,
 * outside every sector-tail sentinel slot).  The volume is then mounted by
 * the driver, whose mount runs NtfsLfsCheckCleanShutdown, and the outcome is
 * read from the mounted volume:
 *
 *   1. Clean 1.0 pair            -> writable, not dirty, version supported.
 *   2. Clean 1.1 pair (NT/XP)    -> writable, not dirty, version supported.
 *      Clean 1.9 pair            -> read-only: an unknown 1.x minor is not
 *                                   a version this LFS writes (Linux ntfs
 *                                   and ntfs-3g refuse it the same way).
 *   3. Clean 2.0 pair            -> the log IS clean, but
 *                                   LogFileVersionUnsupported: read-only.
 *   4. Dirty 2.0 pair            -> dirty, read-only, version captured.
 *   5. Corrupt primary magic     -> the backup copy decides: clean 1.1
 *                                   backup -> writable, its version
 *                                   captured; both corrupt -> read-only.
 *   6. Both pages blank (FF/00)  -> the never-used log of a fresh format:
 *                                   writable.
 *   7. Torn backup restart area  -> the primary decides (clean 1.1 ->
 *                                   writable), version from the primary;
 *                                   a torn backup next to a DIRTY primary
 *                                   stays read-only.
 *   8. Newest copy wins           -> clean backup with a higher LSN than a
 *                                   dirty primary -> writable; dirty
 *                                   newest copy -> read-only.
 * Each mount must leave the $LogFile bytes as it found them on a read-only
 * gate.
 */
#include "lfs_common.h"

static int g_failures;
#define EXPECT(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL: " __VA_ARGS__); \
    fprintf(stderr, " (%s:%d)\n", __FILE__, __LINE__); g_failures++; } } while (0)

static ULONG Bpc;
static UCHAR Pages[2][LOG_PAGE];

static void
BuildPage(PUCHAR Page, BOOLEAN Clean, USHORT Major, USHORT Minor, ULONGLONG Lsn)
{
    NTSTATUS Status = NtfsLfsBuildRestartPage(Fix.Vcb, Page, LOG_PAGE, LogSize, Lsn, 0, Clean);
    EXPECT(NT_SUCCESS(Status), "build restart page 0x%x", (unsigned)Status);
    *(PUSHORT)(Page + NTFS_LFS_RSTR_MINOR_VERSION_OFFSET) = Minor;
    *(PUSHORT)(Page + NTFS_LFS_RSTR_MAJOR_VERSION_OFFSET) = Major;
}

/* Fills the first 128 KiB of the log (and the two pages) with one byte. */
static void
BlankLog(UCHAR Fill)
{
    static UCHAR Blank[2 * NTFS_LOG_MAX_PAGE];
    NTSTATUS Status;

    memset(Blank, Fill, sizeof(Blank));
    memset(Pages, Fill, sizeof(Pages));
    Status = NtfsFixtureDismount(&Fix);
    if (NT_SUCCESS(Status))
        Status = LfsWriteLog(Bpc, 0, Blank, (ULONG)min((ULONGLONG)sizeof(Blank), LogSize));
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status), "blank the log 0x%x", (unsigned)Status);
}

/* Puts the two pages in place offline and mounts.  Returns whether the
 * volume came up writable. */
static BOOLEAN
MountWith(const char *Label, BOOLEAN *Dirty, USHORT *Major, USHORT *Minor, BOOLEAN *Unsupported)
{
    static UCHAR After[2 * LOG_PAGE];
    NTSTATUS Status;
    BOOLEAN Writable;

    Status = NtfsFixtureDismount(&Fix);
    if (NT_SUCCESS(Status))
        Status = LfsWriteLog(Bpc, 0, Pages, sizeof(Pages));
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status), "%s: mount 0x%x", Label, (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return FALSE;
    Writable = !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY);
    *Dirty = Fix.Vcb->LogFileDirty;
    *Major = Fix.Vcb->LogFileMajorVersion;
    *Minor = Fix.Vcb->LogFileMinorVersion;
    *Unsupported = Fix.Vcb->LogFileVersionUnsupported;
    if (!Writable)
    {
        EXPECT(NT_SUCCESS(LfsReadLog(0, After, sizeof(After))) && !memcmp(After, Pages, sizeof(After)),
               "%s: a read-only mount changed the log", Label);
    }
    return Writable;
}

static void
Case(const char *Label, BOOLEAN WantWritable, BOOLEAN WantDirty, USHORT WantMajor, USHORT WantMinor,
     BOOLEAN CheckVersion)
{
    BOOLEAN Dirty = FALSE, Unsupported = FALSE, Writable;
    USHORT Major = 0, Minor = 0;

    Writable = MountWith(Label, &Dirty, &Major, &Minor, &Unsupported);
    EXPECT(Writable == WantWritable, "%s: writable=%d want %d", Label, Writable, WantWritable);
    EXPECT(Dirty == WantDirty, "%s: dirty=%d want %d", Label, Dirty, WantDirty);
    if (CheckVersion)
        EXPECT(Major == WantMajor && Minor == WantMinor, "%s: version %u.%u want %u.%u", Label, Major, Minor,
               WantMajor, WantMinor);
    printf("  %-34s writable=%d dirty=%d version=%u.%u unsupported=%d\n", Label, Writable, Dirty, Major, Minor,
           Unsupported);
}

int main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_lfs_version.img";

    if (!NT_SUCCESS(LfsMountFresh(Img, 512, 4096)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }
    Bpc = Fix.Vcb->NtfsInfo.BytesPerCluster;
    EXPECT(!(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY), "a freshly formatted volume mounts writable");

    BuildPage(Pages[0], TRUE, 1, 0, 0x1000); BuildPage(Pages[1], TRUE, 1, 0, 0x1000);
    Case("1. clean 1.0", TRUE, FALSE, 1, 0, TRUE);
    BuildPage(Pages[0], TRUE, 1, 1, 0x1000); BuildPage(Pages[1], TRUE, 1, 1, 0x1000);
    Case("2. clean 1.1", TRUE, FALSE, 1, 1, TRUE);
    BuildPage(Pages[0], TRUE, 1, 9, 0x1000); BuildPage(Pages[1], TRUE, 1, 9, 0x1000);
    Case("2. clean 1.9 (unknown minor)", FALSE, FALSE, 1, 9, TRUE);
    BuildPage(Pages[0], TRUE, 2, 0, 0x1000); BuildPage(Pages[1], TRUE, 2, 0, 0x1000);
    Case("3. clean 2.0", FALSE, FALSE, 2, 0, TRUE);
    BuildPage(Pages[0], FALSE, 2, 0, 0x1000); BuildPage(Pages[1], FALSE, 2, 0, 0x1000);
    Case("4. dirty 2.0", FALSE, TRUE, 2, 0, TRUE);

    BuildPage(Pages[0], TRUE, 1, 1, 0x1000); BuildPage(Pages[1], TRUE, 1, 1, 0x1000);
    Pages[0][0] = 'X';
    Case("5. corrupt primary, clean backup", TRUE, FALSE, 1, 1, TRUE);
    Pages[1][0] = 'X';
    Case("5. both corrupt", FALSE, TRUE, 0, 0, FALSE);

    /* A never-used log is uniform over everything the gate reads (two
     * maximum-size pages), as the formatter leaves it. */
    BlankLog(0xFF);
    Case("6. blank (FF) log", TRUE, FALSE, 0, 0, FALSE);
    BlankLog(0x00);
    Case("6. blank (00) log", TRUE, FALSE, 0, 0, FALSE);
    BlankLog(0xFF);

    BuildPage(Pages[0], TRUE, 1, 1, 0x1000); BuildPage(Pages[1], TRUE, 1, 1, 0x1000);
    Pages[1][*(PUSHORT)(Pages[1] + 0x18) + 0x16] ^= 0xFF;   /* ClientArrayOffset (area at RestartOffset): torn */
    Case("7. torn backup, clean primary", TRUE, FALSE, 1, 1, TRUE);
    BuildPage(Pages[0], FALSE, 1, 1, 0x1000);
    Case("7. torn backup, dirty primary", FALSE, TRUE, 1, 1, TRUE);

    BuildPage(Pages[0], FALSE, 1, 1, 0x1000); BuildPage(Pages[1], TRUE, 1, 1, 0x2000);
    Case("8. newest copy clean", TRUE, FALSE, 1, 1, TRUE);
    BuildPage(Pages[0], FALSE, 1, 1, 0x3000);
    Case("8. newest copy dirty", FALSE, TRUE, 1, 1, TRUE);

    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    if (g_failures)
    {
        fprintf(stderr, "FAIL: %d check(s)\n", g_failures);
        return 1;
    }
    printf("PASS: $LogFile mount gate (versions, cleanliness, restart copies)\n");
    return 0;
}
