/*
 * test_chkdsk_repair - corruption-injection + detection/repair tests for the
 * NTFS chkdsk engine.
 *
 * A populated NTFS image is produced by the sibling `test_format_copy` binary
 * (driver-written: root files, subdirs, hardlinks, a large multi-INDX-block
 * directory).  We snapshot that pristine image, then for each corruption class
 * copy it, inject, assert detection, repair, and assert a clean re-check.
 *
 * Repair-side asserts that need stages not yet implemented are marked TODO and
 * skipped (they light up as those stages land in chkrepair.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "chk_inject.h"

static int g_fd = -1;
static int io_rd(void *c, ULONGLONG o, void *b, ULONG l)
{ (void)c; return pread(g_fd, b, l, (off_t)o) == (ssize_t)l ? 0 : -1; }
/* Write-failure injection: g_wr_budget < 0 means unlimited; otherwise that
 * many writes succeed and every later one fails (and is counted). */
static long g_wr_budget = -1, g_wr_after_fail = 0;
static int io_wr(void *c, ULONGLONG o, const void *b, ULONG l)
{
    (void)c;
    if (g_wr_budget == 0) { g_wr_after_fail++; return -1; }
    if (g_wr_budget > 0) g_wr_budget--;
    return pwrite(g_fd, b, l, (off_t)o) == (ssize_t)l ? 0 : -1;
}
static int io_fl(void *c) { (void)c; return fsync(g_fd); }
static MKNTFS_IO g_io = { NULL, io_wr, io_rd, io_fl };

static int g_pass = 0, g_fail = 0, g_skip = 0;
static void ok(int cond, const char *name)
{
    if (cond) { printf("PASS %s\n", name); g_pass++; }
    else      { printf("FAIL %s\n", name); g_fail++; }
}
static void skip(const char *name, const char *why)
{ printf("SKIP %s (%s)\n", name, why); g_skip++; }

static int has_code(const NTFS_CHK_RESULT *r, NTFS_CHK_CODE code, ULONG *p0out)
{
    ULONG i;
    for (i = 0; i < r->IssueCount && i < CHK_MAX_ISSUES; i++)
        if (r->Issues[i].Code == code)
        {
            if (p0out) *p0out = (ULONG)r->Issues[i].Param0;
            return 1;
        }
    return 0;
}

static int check(const char *img, int fix, NTFS_CHK_RESULT *r)
{
    NTFS_CHK_OPTIONS o;
    int rc;
    g_fd = open(img, O_RDWR);
    if (g_fd < 0) { perror("open"); return -1; }
    memset(&o, 0, sizeof(o));
    o.FixErrors = fix;
    rc = NtfsChkVolume(&g_io, &o, r);
    close(g_fd);
    g_fd = -1;
    return rc;
}

/* Message-sink capture: concatenate every emitted line so a test can assert
 * the stage banners + summary reached the user-facing sink. */
static char g_msgbuf[4096];
static ULONG g_msglen;
static void cap_msg(void *ctx, const char *msg)
{
    (void)ctx;
    while (msg && *msg && g_msglen + 1 < sizeof(g_msgbuf))
        g_msgbuf[g_msglen++] = *msg++;
    g_msgbuf[g_msglen] = '\0';
}
static int check_msg(const char *img, int fix, NTFS_CHK_RESULT *r)
{
    NTFS_CHK_OPTIONS o;
    int rc;
    g_msglen = 0; g_msgbuf[0] = '\0';
    g_fd = open(img, O_RDWR);
    if (g_fd < 0) { perror("open"); return -1; }
    memset(&o, 0, sizeof(o));
    o.FixErrors = fix;
    o.Message = cap_msg;
    o.MessageCtx = NULL;
    rc = NtfsChkVolume(&g_io, &o, r);
    close(g_fd);
    g_fd = -1;
    return rc;
}

static int copy_img(const char *src, const char *dst)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "cp -f '%s' '%s'", src, dst);
    return system(cmd);
}

/* find a record by name against a given image (opens/closes g_fd) */
static long find_named(const char *img, const char *name, ULONGLONG *parent)
{
    long rec;
    g_fd = open(img, O_RDWR);
    if (g_fd < 0) return -1;
    rec = inj_find_by_name(&g_io, name, parent);
    close(g_fd); g_fd = -1;
    return rec;
}

/* Build the pristine populated image via the sibling test_format_copy tool. */
static int build_pristine(const char *path)
{
    char cmd[1024];
    struct stat st;

    if (access("./test_format_copy", X_OK) != 0)
    {
        fprintf(stderr, "test_format_copy not built; run `make test_format_copy` first\n");
        return -1;
    }
    snprintf(cmd, sizeof(cmd), "./test_format_copy '%s' >/dev/null 2>&1", path);
    if (system(cmd) != 0 || stat(path, &st) != 0)
    {
        fprintf(stderr, "test_format_copy failed to produce %s\n", path);
        return -1;
    }
    return 0;
}

#define WORK "/tmp/test_chkrepair_work.img"

int main(int argc, char **argv)
{
    const char *pristine = (argc > 1) ? argv[1] : "/tmp/test_chkrepair_base.img";
    NTFS_CHK_RESULT r;
    ULONG p0;

    if (build_pristine(pristine) != 0)
        return 2;

    /* baseline: pristine must check clean */
    check(pristine, 0, &r);
    ok(r.ExitStatus == 0 && r.IssueCount == 0, "pristine_clean");
    printf("  pristine: scanned=%lu inuse=%lu used=%llu\n",
           (unsigned long)r.RecordsScanned, (unsigned long)r.RecordsInUse,
           (unsigned long long)r.ClustersUsed);

    /* ---- Class 4: bitmap over-alloc (mark 3 free clusters used) ---- */
    copy_img(pristine, WORK);
    {
        /* clusters near the end of a 64MB/4K volume are free */
        g_fd = open(WORK, O_RDWR);
        ok(inj_bitmap_flip_run(&g_io, 4000, 3, 1) == 0, "inj_bitmap_over");
        close(g_fd); g_fd = -1;
        check(WORK, 0, &r);
        ok(has_code(&r, CHK_ERR_BITMAP_OVERALLOC, &p0), "over_detected");
        /* S4/R6: repair frees the over-allocated clusters */
        check(WORK, 1, &r);
        check(WORK, 0, &r);
        ok(!has_code(&r, CHK_ERR_BITMAP_OVERALLOC, NULL), "over_repaired");
    }

    /* ---- Class 4b: bitmap under-alloc (free a used cluster) ---- */
    copy_img(pristine, WORK);
    {
        /* cluster 2 belongs to $MFT on our layout: definitely in use */
        g_fd = open(WORK, O_RDWR);
        ok(inj_bitmap_flip_run(&g_io, 2, 1, 0) == 0, "inj_bitmap_under");
        close(g_fd); g_fd = -1;
        check(WORK, 0, &r);
        ok(has_code(&r, CHK_ERR_BITMAP_UNDERALLOC, &p0) && p0 == 2,
           "under_detected");
        check(WORK, 1, &r);
        check(WORK, 0, &r);
        ok(!has_code(&r, CHK_ERR_BITMAP_UNDERALLOC, NULL), "under_repaired");
    }

    /* ---- Class 5: link-count corruption on the root directory ---- */
    copy_img(pristine, WORK);
    {
        g_fd = open(WORK, O_RDWR);
        ok(inj_set_linkcount(&g_io, FILE_Root, 99) == 0, "inj_linkcount");
        close(g_fd); g_fd = -1;
        check(WORK, 0, &r);
        ok(has_code(&r, CHK_ERR_LINKCOUNT, &p0) && p0 == FILE_Root,
           "linkcount_detected");
        /* S4/R4: repair rewrites the header LinkCount to the observed count */
        check(WORK, 1, &r);
        check(WORK, 0, &r);
        ok(!has_code(&r, CHK_ERR_LINKCOUNT, NULL), "linkcount_repaired");
    }

    /* ---- Class 5b: MFT bitmap mismatch (mark $MFT's own slot free) ---- */
    copy_img(pristine, WORK);
    {
        g_fd = open(WORK, O_RDWR);
        ok(inj_flip_mft_bitmap_bit(&g_io, FILE_MFT, 0) == 0, "inj_mftbmp");
        close(g_fd); g_fd = -1;
        check(WORK, 0, &r);
        ok(has_code(&r, CHK_ERR_MFTBMP_MISMATCH, NULL), "mftbmp_detected");
        /* S4/R5: repair rewrites $MFT:$BITMAP from the computed record map */
        check(WORK, 1, &r);
        check(WORK, 0, &r);
        ok(!has_code(&r, CHK_ERR_MFTBMP_MISMATCH, NULL), "mftbmp_repaired");
    }

    /* ---- Class 6: smash FILE magic on a subdirectory ---- */
    copy_img(pristine, WORK);
    {
        long dir = find_named(WORK, "docs", NULL);
        if (dir < 0)
            skip("magic_detected", "subdir 'docs' not found");
        else
        {
            g_fd = open(WORK, O_RDWR);
            ok(inj_smash_magic(&g_io, (ULONG)dir) == 0, "inj_smash_magic");
            close(g_fd); g_fd = -1;
            check(WORK, 0, &r);
            ok(has_code(&r, CHK_ERR_REC_MAGIC, &p0) && p0 == (ULONG)dir,
               "magic_detected");
        }
    }

    /* ---- Class 7: cross-link two attributes' data.  Driver-written test
     * files are tiny/resident, so use guaranteed non-resident system
     * streams: repoint $AttrDef:$DATA onto $LogFile's first cluster. ---- */
    copy_img(pristine, WORK);
    {
        g_fd = open(WORK, O_RDWR);
        int ir = inj_crosslink(&g_io, FILE_LogFile, FILE_AttrDef);
        close(g_fd); g_fd = -1;
        if (ir != 0)
        {
            skip("crosslink_detected", "system streams resident");
            skip("crosslink_repaired", "system streams resident");
        }
        else
        {
            check(WORK, 0, &r);
            ok(has_code(&r, CHK_ERR_XLINK, NULL), "crosslink_detected");
            /* S4/R1: the later claimant ($AttrDef) is truncated off the
             * shared cluster.  $AttrDef is a system file, so truncating it is
             * destructive to that stream -- acceptable for the test; assert
             * the xlink clears AND the image still parses (chk completes). */
            check(WORK, 1, &r);
            {
                int rc2 = check(WORK, 0, &r);
                ok(rc2 >= 0 && !has_code(&r, CHK_ERR_XLINK, NULL),
                   "crosslink_repaired");
            }
        }
    }

    /* ---- Class 8: break a file's $FILE_NAME parent ref ---- */
    copy_img(pristine, WORK);
    {
        long f = find_named(WORK, "testfile_002.dat", NULL);
        if (f < 0)
            skip("break_parent_detected", "testfile_002.dat not found");
        else
        {
            g_fd = open(WORK, O_RDWR);
            /* point parent at a bogus record 999999 seq 1 */
            ok(inj_break_fn_parent(&g_io, (ULONG)f,
                                   999999ULL | (1ULL << 48)) == 0,
               "inj_break_parent");
            close(g_fd); g_fd = -1;
            check(WORK, 0, &r);
            /* seen from the file: orphan (its parent is dead) */
            ok(has_code(&r, CHK_ERR_ORPHAN, &p0) && p0 == (ULONG)f,
               "break_parent_detected");
        }
    }

    /* ---- Class 1: delete an index entry (orphan the target) ---- */
    copy_img(pristine, WORK);
    {
        long root = FILE_Root;
        long tgt = find_named(WORK, "testfile_010.dat", NULL);
        if (tgt < 0)
            skip("delete_entry_detected", "testfile_010.dat not found");
        else
        {
            g_fd = open(WORK, O_RDWR);
            int ir = inj_delete_index_entry(&g_io, (ULONG)root, "testfile_010.dat");
            close(g_fd); g_fd = -1;
            if (ir != 0)
                skip("delete_entry_detected",
                     "name not in an INDX block (small index)");
            else
            {
                check(WORK, 0, &r);
                ok(has_code(&r, CHK_ERR_ORPHAN, &p0) && p0 == (ULONG)tgt,
                   "delete_entry_detected");
            }
        }
    }

    /* ---- Class 9 (S5): SMALL $I30 rebuild on a subdirectory ----
     * Corrupt 'docs' INDEX_ROOT header (small resident index) so its ~10
     * children become unreachable, then FixErrors: chk_rebuild_index
     * reconstructs the index from the children's intact ParentRef. */
    copy_img(pristine, WORK);
    {
        long dir = find_named(WORK, "docs", NULL);
        /* an expected child, to confirm it comes back reachable post-rebuild */
        long child = find_named(WORK, "file_003.txt", NULL);
        if (dir < 0 || child < 0)
            skip("index_rebuilt_small", "docs/file_003.txt not found");
        else
        {
            g_fd = open(WORK, O_RDWR);
            ok(inj_corrupt_index_root(&g_io, (ULONG)dir) == 0,
               "inj_corrupt_index_root_small");
            close(g_fd); g_fd = -1;

            /* detection: the dir's index is structurally bad */
            check(WORK, 0, &r);
            ok(has_code(&r, CHK_ERR_INDEX_STRUCT, &p0) && p0 == (ULONG)dir,
               "small_index_bad_detected");

            /* repair: rebuild the small resident index */
            check(WORK, 1, &r);
            ok(r.IndexesRebuilt >= 1, "small_index_rebuilt");

            /* re-check must be fully clean: no INDEX_* on the dir, no ORPHAN
             * for its children (they keep their correct ParentRef). */
            check(WORK, 0, &r);
            ok(r.ExitStatus == 0 && r.IssueCount == 0, "small_rebuild_clean");
            ok(!has_code(&r, CHK_ERR_INDEX_STRUCT, NULL) &&
               !has_code(&r, CHK_ERR_INDEX_ORDER, NULL) &&
               !has_code(&r, CHK_ERR_INDEX_BACKREF, NULL) &&
               !has_code(&r, CHK_ERR_ORPHAN, NULL),
               "small_children_rehomed");
        }
    }

    /* ---- Class 10 (S5): LARGE $I30 rebuild on the ROOT (H2) ----
     * The root holds ~200 files in a multi-INDX index plus the 12 system
     * file names.  Corrupt the root INDEX_ROOT header, rebuild bottom-up
     * (INDX blocks + promoted parent level), re-check clean. */
    copy_img(pristine, WORK);
    {
        long child = find_named(WORK, "testfile_100.dat", NULL);
        if (child < 0)
            skip("index_rebuilt_large", "testfile_100.dat not found");
        else
        {
            g_fd = open(WORK, O_RDWR);
            ok(inj_corrupt_index_root(&g_io, FILE_Root) == 0,
               "inj_corrupt_index_root_large");
            close(g_fd); g_fd = -1;

            check(WORK, 0, &r);
            ok(has_code(&r, CHK_ERR_INDEX_STRUCT, &p0) && p0 == FILE_Root,
               "large_index_bad_detected");

            check(WORK, 1, &r);
            ok(r.IndexesRebuilt >= 1, "large_index_rebuilt");

            /* re-check: root index walks clean, all ~200 files + 12 system
             * names re-homed (no orphans), volume checks clean. */
            check(WORK, 0, &r);
            ok(r.ExitStatus == 0 && r.IssueCount == 0, "large_rebuild_clean");
            ok(!has_code(&r, CHK_ERR_INDEX_STRUCT, NULL) &&
               !has_code(&r, CHK_ERR_INDEX_ORDER, NULL) &&
               !has_code(&r, CHK_ERR_INDEX_BACKREF, NULL) &&
               !has_code(&r, CHK_ERR_INDX_BAD_BLOCK, NULL) &&
               !has_code(&r, CHK_ERR_ORPHAN, NULL),
               "large_children_rehomed");
        }
    }

    /* index_rebuilt (both paths) now covered above. */

    /* H5: no test image has a cluster larger than an index block (4K/4K here
     * gives 1 VCN unit per block), so unit-check the shared VCN-unit rule for
     * the >block case that the rebuilder and walker must agree on. */
    ok(chk_vcn_per_block(4096, 4096) == 1 &&
       chk_vcn_per_block(512, 4096) == 8 &&
       chk_vcn_per_block(8192, 4096) == 4096 / 512 /* 512-byte units */,
       "vcn_per_block_h5_rule");

    /* ---- Class 11 (S6/R3): orphan recovery into found.NNN ----
     * Sever a file from its parent index so it becomes an orphan, then
     * FixErrors: chk_recover_orphans creates found.000 under root and re-homes
     * the orphan there.  Re-check must be fully clean (H2: root + found.000
     * indexes are byte-valid), and structurally the orphan's parent must now be
     * the found.000 record. */
    copy_img(pristine, WORK);
    {
        long f = find_named(WORK, "testfile_020.dat", NULL);
        if (f < 0)
            skip("orphan_repaired", "testfile_020.dat not found");
        else
        {
            /* Orphan it: point its $FILE_NAME parent at a dead record 999999. */
            g_fd = open(WORK, O_RDWR);
            int ir = inj_break_fn_parent(&g_io, (ULONG)f,
                                         999999ULL | (1ULL << 48));
            close(g_fd); g_fd = -1;
            if (ir != 0)
                skip("orphan_repaired", "inj_break_fn_parent failed");
            else
            {
                /* detect-only: reports ORPHAN, nothing repaired */
                check(WORK, 0, &r);
                ok(has_code(&r, CHK_ERR_ORPHAN, &p0) && p0 == (ULONG)f &&
                   r.OrphansRecovered == 0,
                   "orphan_detected");

                /* repair: found.000 created, orphan re-homed */
                check(WORK, 1, &r);
                ok(r.OrphansRecovered >= 1, "orphan_recovered");

                /* re-check the SAME image: must be fully clean (H2 gate) */
                {
                    int rc2 = check(WORK, 0, &r);
                    ok(rc2 == 0 && r.ExitStatus == 0 && r.IssueCount == 0,
                       "orphan_recheck_clean");
                    ok(!has_code(&r, CHK_ERR_ORPHAN, NULL) &&
                       !has_code(&r, CHK_ERR_LINKCOUNT, NULL) &&
                       !has_code(&r, CHK_ERR_MFTBMP_MISMATCH, NULL),
                       "orphan_no_residual_issues");
                }

                /* structural: found.000 exists as a root child, and the
                 * orphan's parent now points at it. */
                {
                    ULONGLONG foundParent = 0, orphanParent = 0;
                    long foundRec = find_named(WORK, "found.000", &foundParent);
                    long orphanRec = find_named(WORK, "testfile_020.dat",
                                                &orphanParent);
                    ok(foundRec >= (long)FILE_FIRST_USER &&
                       (ULONG)(foundParent & 0xFFFFFFFFFFFFULL) == FILE_Root,
                       "found_dir_under_root");
                    ok(orphanRec == f &&
                       (ULONG)(orphanParent & 0xFFFFFFFFFFFFULL) ==
                           (ULONG)foundRec,
                       "orphan_rehomed_under_found");
                }
            }
        }
    }

    /* ---- Class 12 (S6/R3): whole-subdirectory orphan recovery ----
     * Sever the 'config' subdirectory from root: chk_recover_orphans re-homes
     * the directory under found.NNN and its children follow automatically
     * (their parent chain reaches root through found.NNN). */
    copy_img(pristine, WORK);
    {
        long dir = find_named(WORK, "config", NULL);
        if (dir < 0)
            skip("orphan_subdir_repaired", "config subdir not found");
        else
        {
            g_fd = open(WORK, O_RDWR);
            int ir = inj_break_fn_parent(&g_io, (ULONG)dir,
                                         999999ULL | (1ULL << 48));
            close(g_fd); g_fd = -1;
            if (ir != 0)
                skip("orphan_subdir_repaired", "inj_break_fn_parent failed");
            else
            {
                check(WORK, 0, &r);
                ok(has_code(&r, CHK_ERR_ORPHAN, &p0) && p0 == (ULONG)dir,
                   "orphan_subdir_detected");

                check(WORK, 1, &r);
                ok(r.OrphansRecovered >= 1, "orphan_subdir_recovered");

                {
                    int rc2 = check(WORK, 0, &r);
                    ok(rc2 == 0 && r.ExitStatus == 0 && r.IssueCount == 0,
                       "orphan_subdir_recheck_clean");
                }

                /* the subdir is re-homed under found.NNN; its children follow
                 * automatically (parent chain reaches root via found.NNN).  The
                 * clean re-check above already proves no config child was left
                 * orphaned, so the whole subtree is reachable. */
                {
                    ULONGLONG dirParent = 0;
                    long dirRec = find_named(WORK, "config", &dirParent);
                    long foundRec = find_named(WORK, "found.000", NULL);
                    ok(dirRec == dir && foundRec >= (long)FILE_FIRST_USER &&
                       (ULONG)(dirParent & 0xFFFFFFFFFFFFULL) ==
                           (ULONG)foundRec,
                       "subdir_rehomed_under_found");
                }
            }
        }
    }

    /* ---- Class 13 (S7/H8): $LogFile clean-stamp after a repair ----
     * Inject a link-count error (guaranteed to produce a repair), run the
     * fixing pass, then read back both $LogFile restart pages raw and assert
     * they are the CLEAN 'RSTR' landmark, byte-identical, with a valid USA --
     * and that a fresh re-check is still exit=0.  This proves the stamp fires
     * on repair and never corrupts the volume. */
    copy_img(pristine, WORK);
    {
        UCHAR p0buf[8192], p1buf[8192];
        long ps0, ps1;
        int good = 1;

        g_fd = open(WORK, O_RDWR);
        ok(inj_set_linkcount(&g_io, FILE_Root, 77) == 0, "h8_inj_linkcount");
        close(g_fd); g_fd = -1;

        /* Fixing pass: makes at least one repair, so R8 stamps $LogFile. */
        check(WORK, 1, &r);
        ok(r.RepairedCount > 0, "h8_repair_made");

        /* Read the two restart pages raw (fixups NOT applied). */
        g_fd = open(WORK, O_RDWR);
        ps0 = inj_read_logfile_page(&g_io, 0, p0buf, sizeof(p0buf));
        ps1 = inj_read_logfile_page(&g_io, 1, p1buf, sizeof(p1buf));
        close(g_fd); g_fd = -1;

        ok(ps0 > 0 && ps1 == ps0, "h8_logfile_pages_read");
        if (ps0 > 0 && ps1 == ps0)
        {
            /* RSTR magic on both pages. */
            good &= (*(ULONG *)p0buf == NRH_RSTR_TYPE);
            good &= (*(ULONG *)p1buf == NRH_RSTR_TYPE);
            ok(good, "h8_rstr_magic");

            /* Restart area sits at the offset the header records; the CLEAN
             * flag must be set.  LFS restart page header: SystemPageSize at
             * 0x10, LogPageSize at 0x14, RestartOffset at 0x18. */
            {
                USHORT ro = *(USHORT *)(p0buf + 0x18);
                int cleanOk = 0;
                if (ro + 0x10 <= (USHORT)ps0)
                {
                    NTFS_LFS_RESTART_AREA *ra =
                        (NTFS_LFS_RESTART_AREA *)(p0buf + ro);
                    cleanOk = (ra->Flags & NTFS_LFS_RESTART_FLAG_CLEAN) != 0 &&
                              ra->LastLsnDataLength == 0;
                }
                ok(cleanOk, "h8_clean_flag_set");
            }

            /* USA sentinel valid: every sector's trailing USHORT == usa[0]. */
            {
                USHORT usaOff = *(USHORT *)(p0buf + 4);
                USHORT usaCnt = *(USHORT *)(p0buf + 6);
                USHORT usn = *(USHORT *)(p0buf + usaOff);
                ULONG sectors = usaCnt ? (ULONG)(usaCnt - 1) : 0, s;
                int usaOk = (usaCnt > 0);
                for (s = 0; s < sectors; s++)
                {
                    USHORT tail = *(USHORT *)(p0buf + (s + 1) * 512 - 2);
                    if (tail != usn) { usaOk = 0; break; }
                }
                ok(usaOk, "h8_usa_valid");
            }

            /* Both restart pages byte-identical (mkntfs / driver invariant). */
            ok(memcmp(p0buf, p1buf, (size_t)ps0) == 0, "h8_pages_identical");
        }
        else
        {
            skip("h8_rstr_magic", "restart pages unreadable");
            skip("h8_clean_flag_set", "restart pages unreadable");
            skip("h8_usa_valid", "restart pages unreadable");
            skip("h8_pages_identical", "restart pages unreadable");
        }

        /* Stamp must not have broken the volume. */
        {
            int rc2 = check(WORK, 0, &r);
            ok(rc2 == 0 && r.ExitStatus == 0 && r.IssueCount == 0,
               "h8_recheck_clean_after_stamp");
        }
    }

    /* ---- Class 14 (S7b): user-facing message summary ----
     * A repairing pass must emit the three stage banners and a summary whose
     * counters surface RepairedCount and the repair-stage totals. */
    copy_img(pristine, WORK);
    {
        long dir = find_named(WORK, "config", NULL);
        if (dir < 0)
            skip("msg_summary_emitted", "config subdir not found");
        else
        {
            g_fd = open(WORK, O_RDWR);
            int ir = inj_break_fn_parent(&g_io, (ULONG)dir,
                                         999999ULL | (1ULL << 48));
            close(g_fd); g_fd = -1;
            if (ir != 0)
                skip("msg_summary_emitted", "inj_break_fn_parent failed");
            else
            {
                check_msg(WORK, 1, &r);
                ok(strstr(g_msgbuf, "stage 1 of 3") != NULL &&
                   strstr(g_msgbuf, "stage 2 of 3") != NULL &&
                   strstr(g_msgbuf, "stage 3 of 3") != NULL,
                   "msg_stage_banners");
                ok(strstr(g_msgbuf, "problems found") != NULL &&
                   strstr(g_msgbuf, "repaired") != NULL,
                   "msg_summary_emitted");
                /* Orphan recovery ran, so the stage-counter line appears. */
                ok(r.OrphansRecovered >= 1 &&
                   strstr(g_msgbuf, "orphans recovered") != NULL,
                   "msg_orphan_counter_surfaced");
            }
        }
    }

    /* ---- I/O failure: a repair stops at the first failed write ----
     * Budget 0 fails the dirty-flag arm itself; budget 2 lets the arm
     * ($Volume record + its $MFTMirr copy) land and fails the first repair
     * write.  Either way: the run fails with CHK_ERR_IO, nothing is written
     * after the failure, the damage is still there, and (once armed) the
     * volume stays dirty.  A normal /f afterwards still repairs it. */
    {
        static const long budgets[] = { 0, 2 };
        const char *names[2][5] = {
            { "iofail0_rc", "iofail0_io_issue", "iofail0_no_more_writes",
              "iofail0_damage_kept", "iofail0_recovers" },
            { "iofail2_rc", "iofail2_io_issue", "iofail2_no_more_writes",
              "iofail2_damage_kept_dirty", "iofail2_recovers" } };
        int k;
        for (k = 0; k < 2; k++)
        {
            int rc;
            copy_img(pristine, WORK);
            g_fd = open(WORK, O_RDWR);
            ok(inj_set_linkcount(&g_io, FILE_Root, 55) == 0, "iofail_inj_linkcount");
            close(g_fd); g_fd = -1;
            g_wr_budget = budgets[k];
            g_wr_after_fail = 0;
            rc = check(WORK, 1, &r);
            g_wr_budget = -1;
            ok(rc < 0 && r.ExitStatus == 1, names[k][0]);
            ok(has_code(&r, CHK_ERR_IO, NULL), names[k][1]);
            /* Counted: the failing write, plus, once the volume was armed,
             * the best-effort re-dirty of the $Volume record (whose failure
             * skips its mirror copy). No repair write follows the failure. */
            printf("  budget %ld: %ld writes attempted after the failure\n",
                   budgets[k], g_wr_after_fail);
            ok(g_wr_after_fail == (budgets[k] == 0 ? 1 : 2), names[k][2]);
            check(WORK, 0, &r);
            ok(has_code(&r, CHK_ERR_LINKCOUNT, NULL) &&
               (budgets[k] == 0 ? !r.WasDirty : r.WasDirty), names[k][3]);
            check(WORK, 1, &r);
            check(WORK, 0, &r);
            ok(r.IssueCount == 0 && !r.WasDirty, names[k][4]);
        }
    }

    unlink(WORK);
    unlink(pristine);
    printf("\nTEST_DONE %d passed, %d failed, %d skipped\n",
           g_pass, g_fail, g_skip);
    return g_fail ? 1 : 0;
}
