/*
 * fixture_chk - ntfslib's checker for ntfs_fixture (see fixture_chk.h).
 */
#include <stdio.h>
#include <string.h>

#include "chkdsk.h"
#include "fixture_chk.h"

static FIXTURE_CHK_READ g_Read;
static void *g_Context;

static int
chk_read(void *ctx, ULONGLONG off, void *buf, ULONG len)
{
    (void)ctx;
    return g_Read(g_Context, off, buf, len);
}

/* Read-only: a write from the checker would be a checker bug here. */
static int
chk_write(void *ctx, ULONGLONG off, const void *buf, ULONG len)
{
    (void)ctx; (void)buf;
    fprintf(stderr, "fixture_chk: read-only check tried to write %u bytes at %llu\n",
            len, (unsigned long long)off);
    return -1;
}

static int
chk_flush(void *ctx)
{
    (void)ctx;
    return 0;
}

int
FixtureChkVolume(FIXTURE_CHK_READ Read, void *Context, const char *Label)
{
    MKNTFS_IO io = { NULL, chk_write, chk_read, chk_flush };
    NTFS_CHK_OPTIONS opt;
    NTFS_CHK_RESULT r;
    ULONG i;
    int rc;

    g_Read = Read;
    g_Context = Context;
    memset(&opt, 0, sizeof(opt));
    memset(&r, 0, sizeof(r));
    rc = NtfsChkVolume(&io, &opt, &r);
    if (rc < 0)
    {
        fprintf(stderr, "%s: checker could not read the volume (%d)\n", Label, rc);
        NtfsChkFreeResult(&r);
        return -1;
    }
    printf("%s: chkdsk exit=%d inuse=%lu issues=%lu dirty=%d\n", Label, r.ExitStatus,
           (unsigned long)r.RecordsInUse, (unsigned long)r.IssueCount, r.WasDirty);
    for (i = 0; i < r.IssueRecorded; i++)
        printf("%s:   - %s (rec/lcn=%llu p1=%llu)\n", Label,
               NtfsChkCodeString(r.Issues[i].Code),
               (unsigned long long)r.Issues[i].Param0,
               (unsigned long long)r.Issues[i].Param1);
    rc = (r.IssueCount == 0) ? r.ExitStatus : (r.ExitStatus ? r.ExitStatus : 1);
    NtfsChkFreeResult(&r);
    return rc;
}

static FIXTURE_CHK_WRITE g_Write;

static int
chk_repair_write(void *ctx, ULONGLONG off, const void *buf, ULONG len)
{
    (void)ctx;
    return g_Write(g_Context, off, buf, len);
}

int
FixtureChkRepair(FIXTURE_CHK_READ Read, FIXTURE_CHK_WRITE Write, void *Context,
                 const char *Label, int *Unrecovered)
{
    MKNTFS_IO io = { NULL, chk_repair_write, chk_read, chk_flush };
    NTFS_CHK_OPTIONS opt;
    NTFS_CHK_RESULT r;
    ULONG i;
    int rc;

    g_Read = Read;
    g_Write = Write;
    g_Context = Context;
    *Unrecovered = 0;
    memset(&opt, 0, sizeof(opt));
    memset(&r, 0, sizeof(r));
    opt.FixErrors = 1;
    rc = NtfsChkVolume(&io, &opt, &r);
    printf("%s: chkdsk /f exit=%d issues=%lu repaired=%lu dirty=%d\n", Label, r.ExitStatus,
           (unsigned long)r.IssueCount, (unsigned long)r.RepairedCount, r.WasDirty);
    for (i = 0; i < r.IssueRecorded; i++)
    {
        printf("%s:   - %s (rec/lcn=%llu p1=%llu)%s\n", Label,
               NtfsChkCodeString(r.Issues[i].Code),
               (unsigned long long)r.Issues[i].Param0,
               (unsigned long long)r.Issues[i].Param1, r.Issues[i].Fixed ? " fixed" : "");
        if (r.Issues[i].Code == CHK_ERR_LOG_UNRECOVERED)
            *Unrecovered = 1;
    }
    rc = rc < 0 ? -1 : r.ExitStatus;
    NtfsChkFreeResult(&r);
    return rc;
}
