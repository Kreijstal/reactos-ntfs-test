/*
 * fakedisk - a fake block device for ntfslib's real formatter.
 *
 * ntfslib's only format entry point is fmifs's
 *
 *     NtfsFormat(DriveRoot, Callback, QuickFormat, BackwardCompatible,
 *                MediaType, Label, ClusterSize)
 *
 * which opens DriveRoot with NtOpenFile, sizes it with disk IOCTLs, locks and
 * dismounts it, and writes it with NtWriteFile.  Tests call that function
 * directly; fakedisk.c answers every Nt* call it makes from one inserted
 * FAKEDISK, as the storage stack under a RAW-mounted partition would.
 *
 * This header uses only C types so it can be included both from tests built
 * against ntfs_mock.h and from tests built against ntfslib's ntfs_types.h.
 */
#ifndef FAKEDISK_H
#define FAKEDISK_H

#include <stdint.h>

typedef struct _FAKEDISK
{
    /* Set by the test. */
    const uint16_t *Name;        /* NT path the formatter must open (UTF-16) */
    uint64_t Length;             /* partition length in bytes */
    uint32_t SectorSize;         /* bytes per sector */
    uint64_t PartitionOffset;    /* partition start on its disk, in bytes */
    void *Context;
    /* Partition-relative write; 0 on success. */
    int (*Write)(void *Context, uint64_t Offset, const void *Buffer, uint32_t Length);
    /* Makes earlier writes durable; 0 on success.  Used for write-through. */
    int (*Flush)(void *Context);

    /* Observed by the device. */
    uint64_t Writes;
    uint64_t BytesWritten;
    int IoError;                 /* a write was refused or failed */
    int Open;                    /* a handle is open now */
    int Locked;                  /* FSCTL_LOCK_VOLUME held */
    int Dismounted;              /* FSCTL_DISMOUNT_VOLUME seen while locked */
    int FlushesRefused;          /* NtFlushBuffersFile calls (RAW refuses) */
} FAKEDISK;

/* Insert / remove the one device.  Insert fails (-1) if one is present. */
int  FakeDiskInsert(FAKEDISK *Disk);
void FakeDiskRemove(FAKEDISK *Disk);

/* Layout-identical to UNICODE_STRING. */
typedef struct _FAKEDISK_STRING
{
    uint16_t Length;
    uint16_t MaximumLength;
    uint16_t *Buffer;
} FAKEDISK_STRING;

void FakeDiskInitString(FAKEDISK_STRING *String, const uint16_t *Source);

#define FAKEDISK_FIXED_MEDIA 12  /* MEDIA_TYPE FixedMedia */

/* ntfslib.c's entry point, restated with layout-identical host types: its
 * real prototype comes from fmifs headers a host compiler cannot include. */
unsigned char NtfsFormat(FAKEDISK_STRING *DriveRoot, void *Callback,
                         unsigned char QuickFormat, unsigned char BackwardCompatible,
                         int MediaType, FAKEDISK_STRING *Label, uint32_t ClusterSize);

/* Partition-relative pwrite/fsync on a file descriptor holding the whole
 * disk; Context must point to a FAKEDISK_FILE. */
typedef struct _FAKEDISK_FILE
{
    int Fd;
    uint64_t PartitionOffset;
} FAKEDISK_FILE;

int FakeDiskFileWrite(void *Context, uint64_t Offset, const void *Buffer, uint32_t Length);
int FakeDiskFileFlush(void *Context);

/* Convenience: insert a file-backed device named \Device\HostImage, run
 * NtfsFormat(QuickFormat, FixedMedia, Label, ClusterSize) on it, check the
 * device was left closed and unlocked and saw no I/O error, remove it.
 * Returns 0 on success.  Label may be NULL. */
int FakeDiskFormatFile(int Fd, uint64_t PartitionOffset, uint64_t Length,
                       uint32_t SectorSize, uint32_t ClusterSize,
                       const uint16_t *Label);

#endif /* FAKEDISK_H */
