/*
 * fixture_chk - ntfslib's checker for ntfs_fixture.
 *
 * NtfsChkVolume() is built against ntfslib's own on-disk types
 * (ntfs_types.h), which collide with the driver's ntfs.h; this bridge is
 * compiled without the kernel mock and exposes only C types.
 */
#ifndef FIXTURE_CHK_H
#define FIXTURE_CHK_H

#include <stdint.h>

typedef int (*FIXTURE_CHK_READ)(void *Context, uint64_t Offset, void *Buffer, uint32_t Length);

/* Read-only check of the volume Read exposes.  Prints every issue prefixed
 * with Label and returns the checker's ExitStatus (0 = clean), or -1 when
 * it could not run. */
int FixtureChkVolume(FIXTURE_CHK_READ Read, void *Context, const char *Label);

typedef int (*FIXTURE_CHK_WRITE)(void *Context, uint64_t Offset, const void *Buffer, uint32_t Length);

/* chkdsk /f of an unmounted volume.  Returns the checker's ExitStatus (0
 * clean, 1 errors remain, 2 fixed) or -1; *Unrecovered says whether it
 * refused to repair over a $LogFile that has not been recovered. */
int FixtureChkRepair(FIXTURE_CHK_READ Read, FIXTURE_CHK_WRITE Write, void *Context,
                     const char *Label, int *Unrecovered);

#endif /* FIXTURE_CHK_H */
