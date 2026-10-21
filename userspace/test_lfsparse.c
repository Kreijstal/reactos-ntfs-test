/*
 * $LogFile restart-page parsing, through the mount that relies on it.
 *
 * Restart pages are built here independently of the driver's writer,
 * following the documented layout (libfsntfs "New Technologies File System
 * (NTFS)", $LogFile restart page header): magic 'RSTR', update sequence
 * array at 0x1E, SystemPageSize 0x10, LogPageSize 0x14, RestartOffset 0x18,
 * MinorVersion 0x1A, MajorVersion 0x1C, restart area at 0x30 with one
 * client record; the writer side of the USA is applied here too.  They are
 * written into the $LogFile of a volume formatted by ntfslib's NtfsFormat,
 * which the driver then mounts (NtfsLfsCheckCleanShutdown):
 *
 *   1. A well-formed clean pair is accepted: the volume mounts writable,
 *      not dirty, and the CurrentLsn the mount records is the one in the
 *      restart area at RestartOffset.
 *   2. A torn backup (one byte different in a field) is checked on its own:
 *      the valid primary still mounts the volume writable.
 *   3. A tampered USA sentinel makes a page corrupt: both pages tampered ->
 *      read-only, dirty.
 *   4. A wrong magic makes a page corrupt: both -> read-only, dirty.
 *   5. A page that claims a system page size below one sector is corrupt:
 *      both -> read-only.
 *
 * (The old driver's RCRD-page parser fed only the $LogFile dump FSCTL,
 * which was removed (bffd15a26ee); nothing user-visible reads RCRD pages at
 * mount, so those cases have no counterpart here.)
 */
#include "lfs_common.h"

#define SECTOR_BYTES 512
#define SECTORS_PER_PAGE (LOG_PAGE / SECTOR_BYTES)
#define USA_OFFSET 0x1E
#define AREA_OFFSET 0x30

static int g_failures;
#define EXPECT(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL: " __VA_ARGS__); \
    fprintf(stderr, " (%s:%d)\n", __FILE__, __LINE__); g_failures++; } } while (0)

static ULONG Bpc;
static UCHAR Pages[2][LOG_PAGE];

static void
Put16(PUCHAR P, ULONG Off, USHORT V) { memcpy(P + Off, &V, 2); }
static void
Put32(PUCHAR P, ULONG Off, ULONG V) { memcpy(P + Off, &V, 4); }
static void
Put64(PUCHAR P, ULONG Off, ULONGLONG V) { memcpy(P + Off, &V, 8); }

/* A clean restart page with the writer side of the USA applied. */
static void
BuildCleanRstrPage(PUCHAR Page, ULONGLONG CurrentLsn, USHORT UsaNumber)
{
    PUCHAR Area = Page + AREA_OFFSET;
    ULONG i;

    memset(Page, 0, LOG_PAGE);
    memcpy(Page, "RSTR", 4);
    Put16(Page, 0x04, USA_OFFSET);
    Put16(Page, 0x06, SECTORS_PER_PAGE + 1);
    Put64(Page, 0x08, 0);                       /* chkdsk LSN */
    Put32(Page, 0x10, LOG_PAGE);                /* SystemPageSize */
    Put32(Page, 0x14, LOG_PAGE);                /* LogPageSize */
    Put16(Page, 0x18, AREA_OFFSET);             /* RestartOffset */
    Put16(Page, 0x1A, 1);                       /* MinorVersion */
    Put16(Page, 0x1C, 1);                       /* MajorVersion */

    Put64(Area, 0x00, CurrentLsn);
    Put16(Area, 0x08, 1);                       /* LogClients */
    Put16(Area, 0x0A, 0xFFFF);                  /* ClientFreeList */
    Put16(Area, 0x0C, 0);                       /* ClientInUseList */
    Put16(Area, 0x0E, 0x0002);                  /* Flags: clean */
    Put32(Area, 0x10, 0x2C);                    /* SeqNumberBits */
    Put16(Area, 0x14, 0x30 + 0xA0);             /* RestartAreaLength (+1 client) */
    Put16(Area, 0x16, 0x30);                    /* ClientArrayOffset */
    Put64(Area, 0x18, LogSize);                 /* FileSize */
    Put32(Area, 0x20, 0);                       /* LastLsnDataLength */
    Put16(Area, 0x24, 0x30);                    /* RecordHeaderLength */
    Put16(Area, 0x26, 0x40);                    /* LogPageDataOffset */
    Put32(Area, 0x28, 1);                       /* RestartOpenLogCount */
    /* client record 0: "NTFS" */
    Put16(Area, 0x30 + 0x10, 0xFFFF);           /* PrevClient */
    Put16(Area, 0x30 + 0x12, 0xFFFF);           /* NextClient */
    Put32(Area, 0x30 + 0x1C, 8);                /* ClientNameLength (bytes) */
    memcpy(Area + 0x30 + 0x20, L"NTFS", 8);

    /* Writer side of the USA: each sector's last USHORT goes to the array,
     * the sentinel takes its place. */
    Put16(Page, USA_OFFSET, UsaNumber);
    for (i = 0; i < SECTORS_PER_PAGE; i++)
    {
        PUCHAR Tail = Page + (i + 1) * SECTOR_BYTES - 2;
        memcpy(Page + USA_OFFSET + 2 + 2 * i, Tail, 2);
        Put16(Tail, 0, UsaNumber);
    }
}

static BOOLEAN
MountWith(const char *Label, BOOLEAN *Dirty, ULONGLONG *Lsn)
{
    NTSTATUS Status = NtfsFixtureDismount(&Fix);

    if (NT_SUCCESS(Status))
        Status = LfsWriteLog(Bpc, 0, Pages, sizeof(Pages));
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status), "%s: mount 0x%x", Label, (unsigned)Status);
    if (!NT_SUCCESS(Status))
        return FALSE;
    *Dirty = Fix.Vcb->LogFileDirty;
    *Lsn = Fix.Vcb->LogFileLsn;
    return !(Fix.Vcb->Flags & VCB_VOLUME_READ_ONLY);
}

int main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_lfsparse.img";
    BOOLEAN Dirty, Writable;
    ULONGLONG Lsn;

    if (!NT_SUCCESS(LfsMountFresh(Img, SECTOR_BYTES, 4096)))
    {
        fprintf(stderr, "FAIL: could not mount a formatted volume\n");
        return 1;
    }
    Bpc = Fix.Vcb->NtfsInfo.BytesPerCluster;

    /* 1. clean pair */
    BuildCleanRstrPage(Pages[0], 0x0000123456789AB0ULL, 0x42);
    BuildCleanRstrPage(Pages[1], 0x0000123456789AB0ULL, 0x43);
    Writable = MountWith("clean pair", &Dirty, &Lsn);
    EXPECT(Writable && !Dirty, "clean RSTR pair accepted (writable %d dirty %d)", Writable, Dirty);
    EXPECT(Lsn == 0x0000123456789AB0ULL, "CurrentLsn read from RestartOffset (%llx)", (unsigned long long)Lsn);

    /* 2. torn backup */
    Pages[1][AREA_OFFSET + 0x16] ^= 0x01;      /* ClientArrayOffset misaligned */
    Writable = MountWith("torn backup", &Dirty, &Lsn);
    EXPECT(Writable && !Dirty, "torn backup: the primary validates on its own");

    /* 3. USA sentinel tampered on both */
    BuildCleanRstrPage(Pages[0], 0x1000, 0x0A);
    BuildCleanRstrPage(Pages[1], 0x1000, 0x0B);
    Pages[0][SECTOR_BYTES * 2 - 2] ^= 0x01;
    Pages[1][SECTOR_BYTES * 3 - 2] ^= 0x01;
    Writable = MountWith("torn USA", &Dirty, &Lsn);
    EXPECT(!Writable && Dirty, "torn USA rejected (writable %d dirty %d)", Writable, Dirty);

    /* 4. wrong magic on both */
    BuildCleanRstrPage(Pages[0], 0x1000, 0x01);
    BuildCleanRstrPage(Pages[1], 0x1000, 0x02);
    memcpy(Pages[0], "FILE", 4);
    memcpy(Pages[1], "FILE", 4);
    Writable = MountWith("wrong magic", &Dirty, &Lsn);
    EXPECT(!Writable && Dirty, "wrong-magic RSTR rejected (writable %d dirty %d)", Writable, Dirty);

    /* 5. system page size below one sector on both */
    BuildCleanRstrPage(Pages[0], 0x1000, 0x01);
    BuildCleanRstrPage(Pages[1], 0x1000, 0x02);
    Put32(Pages[0], 0x10, 256);
    Put32(Pages[1], 0x10, 256);
    Writable = MountWith("short page", &Dirty, &Lsn);
    EXPECT(!Writable, "a page size below one sector is rejected");

    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    if (g_failures)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_failures);
        return 1;
    }
    printf("PASS: $LogFile restart-page parsing at mount\n");
    return 0;
}
