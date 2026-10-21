/*
 * chk_image - run the ntfslib consistency checker over an EXISTING NTFS
 * image (no formatting, read-only unless -f).  Exit 0 = clean.
 *
 *   ./chk_image <image> [-v] [-f] [-o <byte-offset>]
 *
 * -o lets the checker run against a partition inside a whole-disk raw
 * image (no loop device needed): all volume I/O is shifted by the offset.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "chkdsk.h"

static int g_fd = -1;
static ULONGLONG g_base = 0;

static int img_read(void *ctx, ULONGLONG off, void *buf, ULONG len)
{
    (void)ctx;
    return (pread(g_fd, buf, len, (off_t)(g_base + off)) == (ssize_t)len) ? 0 : -1;
}
static int img_write(void *ctx, ULONGLONG off, const void *buf, ULONG len)
{
    (void)ctx;
    return (pwrite(g_fd, buf, len, (off_t)(g_base + off)) == (ssize_t)len) ? 0 : -1;
}
static int img_flush(void *ctx) { (void)ctx; return 0; }

static MKNTFS_IO g_io = { NULL, img_write, img_read, img_flush };

int main(int argc, char **argv)
{
    NTFS_CHK_OPTIONS opt;
    NTFS_CHK_RESULT r;
    ULONG i;

    if (argc < 2) { fprintf(stderr, "usage: %s <image> [-v] [-f] [-o <byte-offset>]\n", argv[0]); return 2; }

    g_fd = open(argv[1], O_RDWR);
    if (g_fd < 0) { perror("open"); return 2; }

    memset(&opt, 0, sizeof(opt));
    {
        int a;
        for (a = 2; a < argc; a++)
        {
            if (!strcmp(argv[a], "-v"))
                opt.Verbose = 1;
            else if (!strcmp(argv[a], "-f"))
                opt.FixErrors = 1;
            else if (!strcmp(argv[a], "-o") && a + 1 < argc)
                g_base = strtoull(argv[++a], NULL, 0);
            else
            {
                fprintf(stderr, "unknown option '%s'\n", argv[a]);
                return 2;
            }
        }
    }

    NtfsChkVolume(&g_io, &opt, &r);
    printf("chk_image %s: exit=%d scanned=%lu inuse=%lu issues=%lu dirty=%d leaked-clusters=%llu\n",
           argv[1], r.ExitStatus, (unsigned long)r.RecordsScanned,
           (unsigned long)r.RecordsInUse, (unsigned long)r.IssueCount, r.WasDirty,
           (unsigned long long)r.ClustersReserved);
    for (i = 0; i < r.IssueCount && i < CHK_MAX_ISSUES; i++)
        printf("  - %s (rec/lcn=%llu p1=%llu)\n",
               NtfsChkCodeString(r.Issues[i].Code),
               (unsigned long long)r.Issues[i].Param0,
               (unsigned long long)r.Issues[i].Param1);

    close(g_fd);
    return (r.ExitStatus == 0 && r.IssueCount == 0) ? 0 : 1;
}
