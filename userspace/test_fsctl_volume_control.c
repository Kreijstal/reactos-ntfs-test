/*
 * Volume-control FSCTLs through the driver's dispatch routines:
 *   - FSCTL_LOCK_VOLUME
 *   - FSCTL_UNLOCK_VOLUME
 *   - FSCTL_DISMOUNT_VOLUME
 *
 * On a volume formatted by ntfslib's NtfsFormat and mounted by the driver,
 * the state machine is the documented one (FSCTL_LOCK_VOLUME,
 * FSCTL_UNLOCK_VOLUME and FSCTL_DISMOUNT_VOLUME on learn.microsoft.com):
 *   - a lock fails with STATUS_ACCESS_DENIED while another handle is open,
 *     and leaves the volume unlocked;
 *   - with only the volume handle, a lock succeeds; a second lock is
 *     STATUS_ACCESS_DENIED; an unlock succeeds; a second unlock is
 *     STATUS_NOT_LOCKED;
 *   - a dismount needs no lock: from an unlocked volume handle it forces
 *     the volume offline, the VPB is no longer mounted, and the other open
 *     handles fail with STATUS_VOLUME_DISMOUNTED;
 *   - a locked dismount succeeds the same way, and a second dismount is
 *     STATUS_VOLUME_DISMOUNTED;
 *   - a dismount through a handle that is not the volume is refused.
 * The volume mounts again afterwards and stays consistent for ntfslib's
 * checker.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

static int g_fail = 0;
#define EXPECT(cond, msg, ...) do {                                 \
    if (!(cond)) {                                                  \
        fprintf(stderr, "FAIL[%s]: " msg "\n", __func__, ##__VA_ARGS__); \
        g_fail++;                                                   \
    }                                                               \
} while (0)

static NTFS_FIXTURE Fix;

static NTSTATUS
OpenVolume(PFILE_OBJECT *Volume)
{
    return NtfsFixtureCreate(&Fix, NULL, L"", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                             FILE_SYNCHRONOUS_IO_NONALERT, Volume, NULL);
}

static NTSTATUS
Fsctl(PFILE_OBJECT F, ULONG Code)
{
    return NtfsFixtureFsctl(&Fix, F, Code, NULL, 0, NULL, 0, NULL);
}

static void
TestLockPrecondition(void)
{
    PFILE_OBJECT Volume, Other;
    NTSTATUS Status;

    EXPECT(NT_SUCCESS(OpenVolume(&Volume)), "open volume");
    Status = NtfsFixtureOpen(&Fix, L"\\other", 0, &Other);
    EXPECT(NT_SUCCESS(Status), "open \\other = 0x%x", (unsigned)Status);
    Status = Fsctl(Volume, FSCTL_LOCK_VOLUME);
    EXPECT(Status == STATUS_ACCESS_DENIED, "lock with competing handles = 0x%x", (unsigned)Status);
    EXPECT(!(Fix.Vcb->Flags & VCB_VOLUME_LOCKED), "denied lock left the volume unlocked");
    NtfsFixtureClose(&Fix, Other);
    NtfsFixtureClose(&Fix, Volume);
}

static void
TestLockUnlockTransition(void)
{
    PFILE_OBJECT Volume;
    NTSTATUS Status;

    EXPECT(NT_SUCCESS(OpenVolume(&Volume)), "open volume");
    Status = Fsctl(Volume, FSCTL_LOCK_VOLUME);
    EXPECT(NT_SUCCESS(Status), "lock with the sole handle = 0x%x", (unsigned)Status);
    EXPECT(Fix.Vcb->Flags & VCB_VOLUME_LOCKED, "lock set VCB_VOLUME_LOCKED");
    Status = Fsctl(Volume, FSCTL_LOCK_VOLUME);
    EXPECT(Status == STATUS_ACCESS_DENIED, "second lock = 0x%x", (unsigned)Status);
    Status = Fsctl(Volume, FSCTL_UNLOCK_VOLUME);
    EXPECT(NT_SUCCESS(Status), "unlock = 0x%x", (unsigned)Status);
    EXPECT(!(Fix.Vcb->Flags & VCB_VOLUME_LOCKED), "unlock cleared VCB_VOLUME_LOCKED");
    Status = Fsctl(Volume, FSCTL_UNLOCK_VOLUME);
    EXPECT(Status == STATUS_NOT_LOCKED, "second unlock = 0x%x", (unsigned)Status);
    NtfsFixtureClose(&Fix, Volume);
}

static void
TestDismountNeedsVolumeHandle(void)
{
    PFILE_OBJECT File;
    NTSTATUS Status;

    Status = NtfsFixtureOpen(&Fix, L"\\other", 0, &File);
    EXPECT(NT_SUCCESS(Status), "open \\other = 0x%x", (unsigned)Status);
    Status = Fsctl(File, FSCTL_DISMOUNT_VOLUME);
    EXPECT(!NT_SUCCESS(Status), "dismount through a file handle = 0x%x", (unsigned)Status);
    EXPECT(Fix.Vpb->Flags & VPB_MOUNTED, "volume still mounted");
    NtfsFixtureClose(&Fix, File);
}

static void
TestForcedDismount(void)
{
    PFILE_OBJECT Volume, Other;
    UCHAR Buf[512];
    ULONG_PTR Done;
    NTSTATUS Status;

    EXPECT(NT_SUCCESS(OpenVolume(&Volume)), "open volume");
    Status = NtfsFixtureOpen(&Fix, L"\\other", 0, &Other);
    EXPECT(NT_SUCCESS(Status), "open \\other = 0x%x", (unsigned)Status);
    Status = Fsctl(Volume, FSCTL_DISMOUNT_VOLUME);
    EXPECT(NT_SUCCESS(Status), "unlocked dismount = 0x%x", (unsigned)Status);
    EXPECT(!(Fix.Vpb->Flags & VPB_MOUNTED), "dismount cleared VPB_MOUNTED");
    Status = NtfsFixtureRead(&Fix, Other, 0, Buf, sizeof(Buf), FALSE, &Done);
    EXPECT(Status == STATUS_VOLUME_DISMOUNTED, "read on a stale handle = 0x%x", (unsigned)Status);
    Status = Fsctl(Volume, FSCTL_DISMOUNT_VOLUME);
    EXPECT(Status == STATUS_VOLUME_DISMOUNTED, "second dismount = 0x%x", (unsigned)Status);
    NtfsFixtureClose(&Fix, Other);
    NtfsFixtureClose(&Fix, Volume);
    Fix.VolumeDevice = NULL;
    Fix.Vcb = NULL;
    Fix.Vpb->DeviceObject = NULL;
}

static void
TestLockedDismount(void)
{
    PFILE_OBJECT Volume;
    NTSTATUS Status;

    EXPECT(NT_SUCCESS(OpenVolume(&Volume)), "open volume");
    Status = Fsctl(Volume, FSCTL_LOCK_VOLUME);
    EXPECT(NT_SUCCESS(Status), "pre-lock = 0x%x", (unsigned)Status);
    Status = Fsctl(Volume, FSCTL_DISMOUNT_VOLUME);
    EXPECT(NT_SUCCESS(Status), "locked dismount = 0x%x", (unsigned)Status);
    EXPECT(!(Fix.Vpb->Flags & VPB_MOUNTED), "dismount cleared VPB_MOUNTED");
    Status = Fsctl(Volume, FSCTL_DISMOUNT_VOLUME);
    EXPECT(Status == STATUS_VOLUME_DISMOUNTED, "second dismount = 0x%x", (unsigned)Status);
    NtfsFixtureClose(&Fix, Volume);
    Fix.VolumeDevice = NULL;
    Fix.Vcb = NULL;
    Fix.Vpb->DeviceObject = NULL;
}

int
main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_fsctl_volume_control.img";
    PFILE_OBJECT F;
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 32ULL << 20, 512, 4096, NULL) != 0)
        return 2;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreateFile(&Fix, L"\\other", FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not initialize the volume (0x%x)\n", (unsigned)Status);
        return 1;
    }
    NtfsFixtureClose(&Fix, F);

    TestLockPrecondition();
    TestLockUnlockTransition();
    TestDismountNeedsVolumeHandle();
    TestForcedDismount();
    Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status), "remount after forced dismount = 0x%x", (unsigned)Status);
    TestLockedDismount();
    EXPECT(NtfsFixtureCheck(&Fix, "after dismounts") == 0, "volume consistent");
    Status = NtfsFixtureMount(&Fix);
    EXPECT(NT_SUCCESS(Status), "remount after locked dismount = 0x%x", (unsigned)Status);
    Status = NtfsFixtureOpen(&Fix, L"\\other", 0, &F);
    EXPECT(NT_SUCCESS(Status), "files reachable after remount = 0x%x", (unsigned)Status);
    if (NT_SUCCESS(Status))
        NtfsFixtureClose(&Fix, F);
    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);

    if (g_fail != 0)
    {
        fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_fail);
        return 1;
    }
    printf("PASS: volume lock/unlock/dismount FSCTLs enforced the expected state machine\n");
    return 0;
}
