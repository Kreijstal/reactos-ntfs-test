/*
 * win_corpus - build MBR-wrapped NTFS corpus images for the Windows chkdsk
 *              oracle (S8 empirical /f-parity proof).
 *
 * For each corruption class we:
 *   1. take a pristine, driver-populated bare NTFS volume (produced by the
 *      sibling `test_format_copy` tool: root has ~200 testfile_NNN.dat in a
 *      multi-INDX index, plus a `docs` subdir with file_NNN.txt children),
 *   2. wrap it in a real MBR (single type-0x07 NTFS partition at LBA 2048)
 *      and patch the volume BPB HiddenSectors to 2048 so Windows accepts it,
 *   3. inject one corruption class (via chk_inject) THROUGH an offset-shifting
 *      MKNTFS_IO so the SAME partition bytes are seen by our repair and by
 *      Windows,
 *   4. optionally run OUR NtfsChkVolume(FixErrors=1) to repair it,
 *   5. emit the result as a raw .img ready to be dropped in /storage2 as
 *      data2.img and attached to the dockur Windows VM as its second disk.
 *
 * Modes:
 *   win_corpus <class> repaired   <out.img>   inject + OUR repair  (parity)
 *   win_corpus <class> corrupt    <out.img>   inject, NO repair    (neg ctrl)
 *   win_corpus clean    -         <out.img>   pristine, wrapped, untouched
 *
 * Classes: bitmap_under bitmap_over linkcount mftbmp orphan_delete
 *          i30_small i30_large crosslink
 *
 * License: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

#include "fakedisk.h"
#include "chk_inject.h"      /* pulls chkint.h -> chkdsk.h -> mkntfs.h */

/* ---- geometry ---- */
#define SECTOR          512ULL
#define PART_LBA        2048ULL                 /* 1 MiB alignment */
#define PART_OFFSET     (PART_LBA * SECTOR)     /* byte offset of the volume */
#define BPB_HIDDEN_OFF  0x1C                    /* HiddenSectors in NTFS BPB */

/* Root file indices well inside FILE_Root's multi-INDX index. */
#define FILE_Root       5

static int g_fd = -1;

/* Offset-shifting MKNTFS_IO: every access is partition-relative, so our
 * checker/injectors touch exactly the bytes Windows sees in the partition. */
static int io_rd(void *c, ULONGLONG o, void *b, ULONG l)
{ (void)c; return pread (g_fd, b, l, (off_t)(PART_OFFSET + o)) == (ssize_t)l ? 0 : -1; }
static int io_wr(void *c, ULONGLONG o, const void *b, ULONG l)
{ (void)c; return pwrite(g_fd, b, l, (off_t)(PART_OFFSET + o)) == (ssize_t)l ? 0 : -1; }
static int io_fl(void *c) { (void)c; return fsync(g_fd); }
static MKNTFS_IO g_io = { NULL, io_wr, io_rd, io_fl };

static void put_le32(unsigned char *p, unsigned long v)
{ p[0]=v&0xFF; p[1]=(v>>8)&0xFF; p[2]=(v>>16)&0xFF; p[3]=(v>>24)&0xFF; }

/* Build a format-only (NO files) bare NTFS volume directly via ntfslib's
 * NtfsFormat.  This isolates the formatter from any test-harness file-population noise so the
 * Windows chkdsk oracle measures the pure format. */
static int g_empty_fd = -1;

static int build_empty_bare(const char *path)
{
    off_t img_size = (off_t)64 * 1024 * 1024;   /* 64 MiB bare volume */
    int ret;

    g_empty_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (g_empty_fd < 0) { perror("open empty bare"); return -1; }
    if (ftruncate(g_empty_fd, img_size) < 0) {
        perror("ftruncate empty"); close(g_empty_fd); g_empty_fd = -1; return -1;
    }

    /* 512-byte sectors, 4 KiB clusters, the formatter's fixed 1 KiB file
     * records and 4 KiB index records. */
    ret = FakeDiskFormatFile(g_empty_fd, 0, (uint64_t)img_size, 512, 4096, NULL);
    if (ret < 0) {
        fprintf(stderr, "NtfsFormat (empty) failed: %d\n", ret);
        close(g_empty_fd); g_empty_fd = -1; return -1;
    }
    fsync(g_empty_fd);
    close(g_empty_fd); g_empty_fd = -1;
    return 0;
}

/* Build the pristine populated bare volume via test_format_copy. */
static int build_pristine(const char *path)
{
    char cmd[1024];
    struct stat st;
    if (access("./test_format_copy", X_OK) != 0) {
        fprintf(stderr, "test_format_copy not built; run `make test_format_copy`\n");
        return -1;
    }
    snprintf(cmd, sizeof(cmd), "./test_format_copy '%s' >/dev/null 2>&1", path);
    if (system(cmd) != 0 || stat(path, &st) != 0) {
        fprintf(stderr, "test_format_copy failed to produce %s\n", path);
        return -1;
    }
    return 0;
}

/* Copy the bare volume `bare` into `out` shifted to PART_OFFSET, prepend an
 * MBR (one active type-0x07 partition at LBA 2048), and patch the volume BPB
 * HiddenSectors to 2048.  Returns bare volume size in bytes, or -1. */
static long long wrap_image(const char *bare, const char *out)
{
    int bfd, ofd;
    struct stat st;
    unsigned char buf[1 << 20];
    unsigned char mbr[512];
    ssize_t n;
    off_t woff;
    unsigned long long vol_sectors;

    bfd = open(bare, O_RDONLY);
    if (bfd < 0) { perror("open bare"); return -1; }
    if (fstat(bfd, &st) != 0) { perror("fstat"); close(bfd); return -1; }

    ofd = open(out, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (ofd < 0) { perror("open out"); close(bfd); return -1; }

    /* copy the volume to the partition offset */
    woff = (off_t)PART_OFFSET;
    while ((n = read(bfd, buf, sizeof(buf))) > 0) {
        if (pwrite(ofd, buf, n, woff) != n) { perror("pwrite vol"); goto fail; }
        woff += n;
    }
    if (n < 0) { perror("read bare"); goto fail; }
    close(bfd); bfd = -1;

    /* MBR: active, type 0x07, LBA start = PART_LBA, count = volume sectors */
    vol_sectors = (unsigned long long)st.st_size / SECTOR;
    memset(mbr, 0, sizeof(mbr));
    mbr[0x1BE + 0] = 0x80;                       /* bootable */
    mbr[0x1BE + 1] = 0xFE;                       /* dummy CHS start */
    mbr[0x1BE + 2] = 0xFF;
    mbr[0x1BE + 3] = 0xFF;
    mbr[0x1BE + 4] = 0x07;                       /* NTFS/HPFS/IFS */
    mbr[0x1BE + 5] = 0xFE;                       /* dummy CHS end */
    mbr[0x1BE + 6] = 0xFF;
    mbr[0x1BE + 7] = 0xFF;
    put_le32(&mbr[0x1BE + 8],  (unsigned long)PART_LBA);
    put_le32(&mbr[0x1BE + 12], (unsigned long)vol_sectors);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (pwrite(ofd, mbr, sizeof(mbr), 0) != (ssize_t)sizeof(mbr)) {
        perror("pwrite mbr"); goto fail;
    }

    /* Patch the volume BPB HiddenSectors so it matches the partition LBA. */
    {
        unsigned char h[4];
        put_le32(h, (unsigned long)PART_LBA);
        if (pwrite(ofd, h, 4, (off_t)(PART_OFFSET + BPB_HIDDEN_OFF)) != 4) {
            perror("pwrite hidden"); goto fail;
        }
    }

    fsync(ofd);
    close(ofd);
    return (long long)st.st_size;

fail:
    if (bfd >= 0) close(bfd);
    if (ofd >= 0) close(ofd);
    return -1;
}

/* find a record by ASCII name against the wrapped image (g_fd already open) */
static long find_named(const char *name, ULONGLONG *parent)
{ return inj_find_by_name(&g_io, name, parent); }

/* Run OUR NtfsChkVolume; fix=1 repairs.  Returns ExitStatus or -1. */
static int run_chk(int fix, NTFS_CHK_RESULT *r)
{
    NTFS_CHK_OPTIONS o;
    int rc;
    memset(&o, 0, sizeof(o));
    o.FixErrors = fix;
    rc = NtfsChkVolume(&g_io, &o, r);
    return rc;
}

/* Inject the named corruption class on the currently-open wrapped image.
 * Returns 0 on success, negative on failure, 1 if class needs skipping. */
static int inject_class(const char *cls)
{
    if (!strcmp(cls, "clean") || !strcmp(cls, "empty"))
        return 0;

    if (!strcmp(cls, "bitmap_over"))
        return inj_bitmap_flip_run(&g_io, 4000, 3, 1);   /* free->used */

    if (!strcmp(cls, "bitmap_under"))
        return inj_bitmap_flip_run(&g_io, 2, 1, 0);      /* used->free (MFT) */

    if (!strcmp(cls, "linkcount"))
        return inj_set_linkcount(&g_io, FILE_Root, 99);

    if (!strcmp(cls, "mftbmp"))
        return inj_flip_mft_bitmap_bit(&g_io, 0 /*FILE_MFT*/, 0);

    if (!strcmp(cls, "orphan_delete")) {
        /* orphan a root child by deleting its INDX index entry */
        if (find_named("testfile_010.dat", NULL) < 0) return -2;
        return inj_delete_index_entry(&g_io, FILE_Root, "testfile_010.dat");
    }

    if (!strcmp(cls, "i30_small")) {
        long dir = find_named("docs", NULL);
        if (dir < 0) return -2;
        return inj_corrupt_index_root(&g_io, (ULONG)dir);
    }

    if (!strcmp(cls, "i30_large"))
        return inj_corrupt_index_root(&g_io, FILE_Root);

    if (!strcmp(cls, "crosslink"))
        return inj_crosslink(&g_io, 2 /*FILE_LogFile*/, 4 /*FILE_AttrDef*/);

    fprintf(stderr, "unknown class '%s'\n", cls);
    return -3;
}

int main(int argc, char **argv)
{
    const char *cls, *mode, *out;
    const char *pristine = "/tmp/win_corpus_base.img";
    NTFS_CHK_RESULT r;
    long long volsz;
    int ir, do_repair;

    if (argc < 4) {
        fprintf(stderr,
          "usage: %s <class> <repaired|corrupt> <out.img>\n"
          "  classes: clean empty bitmap_under bitmap_over linkcount mftbmp\n"
          "           orphan_delete i30_small i30_large crosslink\n", argv[0]);
        return 2;
    }
    cls  = argv[1];
    mode = argv[2];
    out  = argv[3];
    do_repair = !strcmp(mode, "repaired");

    if (!strcmp(cls, "empty")) {
        /* Format-only, no files: pure mkntfs measurement for the oracle. */
        if (build_empty_bare(pristine) != 0) return 3;
    } else {
        if (build_pristine(pristine) != 0) return 3;
    }

    volsz = wrap_image(pristine, out);
    if (volsz < 0) { fprintf(stderr, "wrap_image failed\n"); return 4; }

    g_fd = open(out, O_RDWR);
    if (g_fd < 0) { perror("open out rw"); return 5; }

    /* sanity: the wrapped image must check clean before we corrupt it */
    memset(&r, 0, sizeof(r));
    run_chk(0, &r);
    if (r.ExitStatus != 0 || r.IssueCount != 0) {
        fprintf(stderr, "PRISTINE-WRAP NOT CLEAN: exit=%d issues=%lu\n",
                r.ExitStatus, (unsigned long)r.IssueCount);
        close(g_fd); return 6;
    }

    ir = inject_class(cls);
    if (ir == -2) {
        fprintf(stderr, "SKIP class %s: prerequisite record not found\n", cls);
        close(g_fd); return 7;
    }
    if (ir < 0) { fprintf(stderr, "inject %s failed (%d)\n", cls, ir); close(g_fd); return 8; }

    if (strcmp(cls, "clean") != 0 && strcmp(cls, "empty") != 0) {
        /* confirm OUR checker detects it (proves the corpus is really dirty) */
        memset(&r, 0, sizeof(r));
        run_chk(0, &r);
        fprintf(stderr, "[%s] post-inject: exit=%d issues=%lu\n",
                cls, r.ExitStatus, (unsigned long)r.IssueCount);
        if (r.IssueCount == 0) {
            fprintf(stderr, "WARN: injection produced no detectable issue\n");
        }
    }

    if (do_repair && strcmp(cls, "clean") != 0 && strcmp(cls, "empty") != 0) {
        memset(&r, 0, sizeof(r));
        run_chk(1, &r);   /* repair */
        memset(&r, 0, sizeof(r));
        run_chk(0, &r);   /* re-check */
        fprintf(stderr, "[%s] post-repair: exit=%d issues=%lu repaired=%lu\n",
                cls, r.ExitStatus, (unsigned long)r.IssueCount,
                (unsigned long)r.RepairedCount);
        if (r.ExitStatus != 0 || r.IssueCount != 0) {
            fprintf(stderr, "ERROR: OUR checker still reports issues post-repair\n");
            close(g_fd); return 9;
        }
    }

    fsync(g_fd);
    close(g_fd); g_fd = -1;

    printf("OK class=%s mode=%s out=%s vol_bytes=%lld part_off=%llu\n",
           cls, mode, out, volsz, (unsigned long long)PART_OFFSET);
    return 0;
}
