/*
 * test_chkdsk - exercise the ntfslib NTFS consistency checker/repair core
 * against real NTFS images produced by mkntfs (ntfsprogs).
 *
 * Build (see Makefile target `test-chkdsk`):
 *   gcc ... test_chkdsk.c $(NTFSLIB)/chkdsk.c -o test_chkdsk
 *
 * Steps:
 *   1. mkntfs a fresh 32MB volume   -> expect CLEAN
 *   2. clear a used cluster's $Bitmap bit -> expect UNDERALLOC, then repair -> CLEAN
 *   3. force the $Volume dirty flag -> expect DIRTY, then repair -> CLEAN
 *   4. corrupt a FILE record magic  -> expect detection
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include "chkdsk.h"

/* test-only helpers exported by chkdsk.c */
extern int NtfsChkTestClearMftBit(const MKNTFS_IO *io, ULONGLONG *clearedLcn);
#include "fakedisk.h"

static int g_fd = -1;

static int img_read(void *ctx, ULONGLONG off, void *buf, ULONG len)
{
    (void)ctx;
    return (pread(g_fd, buf, len, (off_t)off) == (ssize_t)len) ? 0 : -1;
}
static int img_write(void *ctx, ULONGLONG off, const void *buf, ULONG len)
{
    (void)ctx;
    return (pwrite(g_fd, buf, len, (off_t)off) == (ssize_t)len) ? 0 : -1;
}
static int img_flush(void *ctx) { (void)ctx; return fsync(g_fd); }

static MKNTFS_IO g_io = { NULL, img_write, img_read, img_flush };

static int g_pass = 0, g_fail = 0;
static void ok(int cond, const char *name)
{
    if (cond) { printf("PASS %s\n", name); g_pass++; }
    else      { printf("FAIL %s\n", name); g_fail++; }
}

static void dump(const char *tag, const NTFS_CHK_RESULT *r)
{
    ULONG i;
    printf("  [%s] exit=%d scanned=%lu inuse=%lu used=%llu reserved=%llu "
           "issues=%lu repaired=%lu dirty=%d\n",
           tag, r->ExitStatus, (unsigned long)r->RecordsScanned,
           (unsigned long)r->RecordsInUse, (unsigned long long)r->ClustersUsed,
           (unsigned long long)r->ClustersReserved, (unsigned long)r->IssueCount,
           (unsigned long)r->RepairedCount, r->WasDirty);
    for (i = 0; i < r->IssueCount && i < CHK_MAX_ISSUES; i++)
        printf("    - %s (rec/lcn=%llu p1=%llu)%s\n",
               NtfsChkCodeString(r->Issues[i].Code),
               (unsigned long long)r->Issues[i].Param0,
               (unsigned long long)r->Issues[i].Param1,
               r->Issues[i].Fixed ? " [FIXED]" : "");
}

static int make_image(const char *path)
{
    char cmd[512];
    /* 32 MiB image, quick format, force (regular file), 512B sectors. */
    snprintf(cmd, sizeof(cmd),
             "truncate -s 33554432 '%s' && "
             "mkntfs -F -Q -s 512 -L chkdsktest '%s' >/dev/null 2>&1",
             path, path);
    if (system(cmd) != 0)
    {
        fprintf(stderr, "mkntfs failed (is ntfsprogs installed?)\n");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *img = (argc > 1) ? argv[1] : "/tmp/test_chkdsk.img";
    NTFS_CHK_OPTIONS opt;
    NTFS_CHK_RESULT r;
    int verbose = (argc > 2 && !strcmp(argv[2], "-v"));

    if (make_image(img) != 0)
        return 2;
    g_fd = open(img, O_RDWR);
    if (g_fd < 0) { perror("open"); return 2; }

    memset(&opt, 0, sizeof(opt));
    opt.Verbose = verbose;

    /* ---- 1. clean volume ---- */
    NtfsChkVolume(&g_io, &opt, &r);
    dump("clean", &r);
    ok(r.ExitStatus == 0 && r.IssueCount == 0, "clean_volume_passes");
    ok(r.RecordsInUse > 0 && r.ClustersUsed > 0, "clean_volume_accounted");

    /* ---- 2. bitmap underalloc + repair ---- */
    {
        ULONGLONG lcn = 0;
        ok(NtfsChkTestClearMftBit(&g_io, &lcn) == 0, "seed_bitmap_underalloc");

        NtfsChkVolume(&g_io, &opt, &r);
        dump("bitmap-corrupt", &r);
        ok(r.ExitStatus == 1 && r.IssueCount >= 1, "underalloc_detected");
        {
            ULONG i, found = 0;
            for (i = 0; i < r.IssueCount; i++)
                if (r.Issues[i].Code == CHK_ERR_BITMAP_UNDERALLOC &&
                    r.Issues[i].Param0 == lcn)
                    found = 1;
            ok(found, "underalloc_reports_correct_lcn");
        }

        opt.FixErrors = 1;
        NtfsChkVolume(&g_io, &opt, &r);
        dump("bitmap-repair", &r);
        ok(r.ExitStatus == 2 && r.RepairedCount >= 1, "underalloc_repaired");

        opt.FixErrors = 0;
        NtfsChkVolume(&g_io, &opt, &r);
        dump("bitmap-recheck", &r);
        ok(r.ExitStatus == 0 && r.IssueCount == 0, "clean_after_bitmap_repair");
    }

    /* ---- 3. volume dirty flag + repair ---- */
    {
        ok(NtfsChkSetVolumeDirty(&g_io) == 0, "seed_volume_dirty");

        NtfsChkVolume(&g_io, &opt, &r);
        dump("dirty", &r);
        ok(r.WasDirty && r.ExitStatus == 1, "dirty_detected");

        opt.FixErrors = 1;
        NtfsChkVolume(&g_io, &opt, &r);
        dump("dirty-repair", &r);
        ok(r.ExitStatus == 2 && r.RepairedCount >= 1, "dirty_repaired");

        opt.FixErrors = 0;
        NtfsChkVolume(&g_io, &opt, &r);
        dump("dirty-recheck", &r);
        ok(!r.WasDirty && r.ExitStatus == 0, "clean_after_dirty_repair");
    }

    /* ---- 4. corrupt a FILE record magic ---- */
    {
        /* Rewrite image clean, then smash the root dir (record 5) magic byte. */
        UCHAR bootbuf[512];
        NTFS_BOOT_SECTOR *bs = (NTFS_BOOT_SECTOR *)bootbuf;
        ULONGLONG mftOff;
        ULONG recSize;
        UCHAR bad = 'X';

        close(g_fd);
        make_image(img);
        g_fd = open(img, O_RDWR);

        pread(g_fd, bootbuf, 512, 0);
        recSize = (bs->ClustersPerMftRecord < 0)
                    ? (1u << (-bs->ClustersPerMftRecord))
                    : (ULONG)bs->ClustersPerMftRecord * bs->BytesPerSector * bs->SectorsPerCluster;
        mftOff = bs->MftStartLcn * bs->BytesPerSector * bs->SectorsPerCluster;
        /* record 5 = root dir; overwrite the 'F' of 'FILE' */
        pwrite(g_fd, &bad, 1, (off_t)(mftOff + 5 * recSize));

        NtfsChkVolume(&g_io, &opt, &r);
        dump("magic-corrupt", &r);
        {
            ULONG i, found = 0;
            for (i = 0; i < r.IssueCount; i++)
                if (r.Issues[i].Code == CHK_ERR_REC_MAGIC && r.Issues[i].Param0 == 5)
                    found = 1;
            ok(found && r.ExitStatus == 1, "magic_corruption_detected");
        }
    }

    /* ---- 5. ntfslib's own NtfsFormat -> checker must call it clean ----
     * Guards the formatter<->checker contract (and the shared builder
     * helpers in ntfspriv.h) independently of ntfsprogs. */
    {
        close(g_fd);
        unlink(img);
        g_fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (g_fd < 0) { perror("open own-format"); return 2; }
        if (ftruncate(g_fd, 32 * 1024 * 1024) != 0) { perror("truncate"); return 2; }

        /* ClusterSize 0: the formatter's default for the volume size. */
        ok(FakeDiskFormatFile(g_fd, 0, 32 * 1024 * 1024, 512, 0, NULL) == 0,
           "own_ntfslib_format");

        opt.FixErrors = 0;
        NtfsChkVolume(&g_io, &opt, &r);
        dump("own-format", &r);
        ok(r.ExitStatus == 0 && r.IssueCount == 0 && r.RecordsInUse > 0,
           "own_format_checks_clean");
    }

    close(g_fd);
    unlink(img);
    printf("\nTEST_DONE %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
