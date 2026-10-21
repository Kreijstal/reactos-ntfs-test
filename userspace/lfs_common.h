/*
 * $LogFile helpers for the LFS tests: a volume formatted by ntfslib's
 * NtfsFormat, mounted by the driver (ntfs_fixture), and its $LogFile's
 * restart pages read and written raw between mounts.
 */
#ifndef LFS_COMMON_H
#define LFS_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"
#include "lfswrite.h"

static NTFS_FIXTURE Fix;
static LONGLONG LogLcn;          /* first cluster of $LogFile */
static ULONGLONG LogSize;        /* its data size */
static ULONG LogContig;          /* contiguous bytes from LogLcn */
static ULONG LogBpc;             /* volume geometry, kept for unmounted reads */
static ULONG LogSectorBytes;

#define LOG_PAGE 4096

static NTSTATUS
LfsLocateLog(void)
{
    PDEVICE_EXTENSION Vcb = Fix.Vcb;
    PFILE_RECORD_HEADER Rec = malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    LONGLONG Count;
    NTSTATUS Status = ReadFileRecord(Vcb, NTFS_FILE_LOGFILE, Rec);

    if (NT_SUCCESS(Status))
        Status = FindAttribute(Vcb, Rec, AttributeData, L"", 0, &Ctx, NULL);
    if (NT_SUCCESS(Status))
    {
        LogBpc = Vcb->NtfsInfo.BytesPerCluster;
        LogSectorBytes = Vcb->NtfsInfo.BytesPerSector;
        LogSize = AttributeDataLength(Ctx->pRecord);
        if (!FsRtlLookupLargeMcbEntry(&Ctx->DataRunsMCB, 0, &LogLcn, &Count, NULL, NULL, NULL) || LogLcn < 0)
            Status = STATUS_FILE_CORRUPT_ERROR;
        else
            LogContig = (ULONG)min((ULONGLONG)Count * Vcb->NtfsInfo.BytesPerCluster, 1ULL << 30);
        ReleaseAttributeContext(Ctx);
    }
    free(Rec);
    return Status;
}

static NTSTATUS
LfsMountFresh(const char *Img, ULONG SectorSize, ULONG ClusterSize)
{
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 64ULL << 20, SectorSize, ClusterSize, NULL) != 0)
        return STATUS_UNSUCCESSFUL;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, SectorSize, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (NT_SUCCESS(Status))
        Status = LfsLocateLog();
    return Status;
}

/* Raw $LogFile bytes, volume unmounted or not: straight from the disk. */
static NTSTATUS
LfsReadLog(ULONG Offset, PVOID Buffer, ULONG Length)
{
    if (Offset + Length > LogContig)
        return STATUS_INVALID_PARAMETER;
    return NtfsFixtureReadRaw(&Fix, LogLcn * LogBpc + Offset, Buffer, Length);
}

static NTSTATUS
LfsWriteLog(ULONG BytesPerCluster, ULONG Offset, const VOID *Buffer, ULONG Length)
{
    if (Offset + Length > LogContig)
        return STATUS_INVALID_PARAMETER;
    return NtfsFixtureWriteRaw(&Fix, LogLcn * BytesPerCluster + Offset, Buffer, Length);
}

/* ---- record pages, as recovery reads them (lfs_page.h) ---------------- */

#include "lfs_page.h"

/* The newest version of the record page at Offset: the page in place or a
 * tail copy of it, update sequence array undone. */
static BOOLEAN
LfsReadNewestPage(ULONG Offset, PUCHAR Out, PULONGLONG LastLsn)
{
    static UCHAR Real[LOG_PAGE], Copy[2][LOG_PAGE];

    if (!NT_SUCCESS(LfsReadLog(Offset, Real, LOG_PAGE)) ||
        !NT_SUCCESS(LfsReadLog(2 * LOG_PAGE, Copy[0], LOG_PAGE)) ||
        !NT_SUCCESS(LfsReadLog(3 * LOG_PAGE, Copy[1], LOG_PAGE)))
        return FALSE;
    return LfsNewestPage(Real, Copy[0], Copy[1], Offset, LogSectorBytes, Out, LastLsn) != 0;
}

/* Applies Patch to every valid version of the record page at Offset (the
 * page in place and its tail copies), and writes them back.  Returns how
 * many versions were patched. */
static ULONG
LfsPatchPageVersions(ULONG Offset, VOID (*Patch)(PUCHAR Page, PVOID Context), PVOID Context)
{
    static UCHAR Raw[LOG_PAGE], Plain[LOG_PAGE];
    ULONG Where[3], k, i, Patched = 0;
    USHORT UsaOffset, UsaCount;

    Where[0] = Offset;
    Where[1] = 2 * LOG_PAGE;
    Where[2] = 3 * LOG_PAGE;
    for (k = 0; k < 3; k++)
    {
        ULONGLONG Names;

        if (!NT_SUCCESS(LfsReadLog(Where[k], Raw, LOG_PAGE)) || !LfsUnfixPage(Raw, Plain, LogSectorBytes))
            continue;
        memcpy(&Names, Plain + 0x08, 8);
        if (k != 0 && Names != Offset)
            continue;
        Patch(Plain, Context);
        /* Re-apply the update sequence array with the page's own number. */
        memcpy(&UsaOffset, Plain + 4, 2);
        memcpy(&UsaCount, Plain + 6, 2);
        for (i = 1; i < UsaCount; i++)
        {
            memcpy(Plain + UsaOffset + 2 * i, Plain + i * LogSectorBytes - 2, 2);
            memcpy(Plain + i * LogSectorBytes - 2, Plain + UsaOffset, 2);
        }
        if (NT_SUCCESS(LfsWriteLog(LogBpc, Where[k], Plain, LOG_PAGE)))
            Patched++;
    }
    return Patched;
}

/* Tears every valid version of the record page at Offset: its third
 * sector no longer matches the update sequence array.  Returns how many. */
static ULONG
LfsTearPageVersions(ULONG Offset)
{
    static UCHAR Raw[LOG_PAGE], Plain[LOG_PAGE];
    ULONG Where[3], k, Torn = 0;

    Where[0] = Offset;
    Where[1] = 2 * LOG_PAGE;
    Where[2] = 3 * LOG_PAGE;
    for (k = 0; k < 3; k++)
    {
        ULONGLONG Names;

        if (!NT_SUCCESS(LfsReadLog(Where[k], Raw, LOG_PAGE)) || !LfsUnfixPage(Raw, Plain, LogSectorBytes))
            continue;
        memcpy(&Names, Plain + 0x08, 8);
        if (k != 0 && Names != Offset)
            continue;
        Raw[3 * LogSectorBytes - 1] ^= 0x55;
        if (NT_SUCCESS(LfsWriteLog(LogBpc, Where[k], Raw, LOG_PAGE)))
            Torn++;
    }
    return Torn;
}

/* The header of the record at Lsn (the client's part too, which may
 * continue on the next page), from the newest versions of its pages. */
static BOOLEAN
LfsReadRecordHeader(ULONG SeqBits, ULONGLONG Lsn, PNTFS_LFS_RECORD_HEADER Out)
{
    static UCHAR Page[LOG_PAGE];
    ULONG Offset = NtfsLfsLsnToOffset(SeqBits, Lsn), Within = Offset % LOG_PAGE, Part;
    ULONG At = Offset - Within;
    ULONGLONG Last;

    if (Offset < 4 * LOG_PAGE || Within < 0x40 || LOG_PAGE - Within < 0x30 ||
        !LfsReadNewestPage(At, Page, &Last) || Last < Lsn)
        return FALSE;
    Part = min((ULONG)sizeof(*Out), LOG_PAGE - Within);
    memcpy(Out, Page + Within, Part);
    if (Part < sizeof(*Out))
    {
        At += LOG_PAGE;
        if (At >= LogSize)
            At = 4 * LOG_PAGE;
        if (!LfsReadNewestPage(At, Page, &Last) || Last < Lsn)
            return FALSE;
        memcpy((PUCHAR)Out + Part, Page + 0x40, sizeof(*Out) - Part);
    }
    return Out->ThisLsn == Lsn;
}

/* Where the record after Rec goes: right behind it (records are packed),
 * or past the next page's header when its own header would not fit. */
static ULONGLONG
LfsNextRecordLsn(ULONG SeqBits, const NTFS_LFS_RECORD_HEADER *Rec)
{
    ULONG OffsetBits = 64 - SeqBits, Offset = NtfsLfsLsnToOffset(SeqBits, Rec->ThisLsn);
    ULONGLONG Seq = Rec->ThisLsn >> OffsetBits;
    ULONG Length = (0x30 + Rec->ClientDataLength + 7) & ~7, Page = Offset - Offset % LOG_PAGE;
    ULONG Room = LOG_PAGE - (Offset - Page);

    while (Length > Room)
    {
        Length -= Room;
        Page += LOG_PAGE;
        if (Page >= LogSize)
        {
            Page = 4 * LOG_PAGE;
            Seq++;
        }
        Offset = Page + 0x40;
        Room = LOG_PAGE - 0x40;
    }
    Offset += Length;
    if (LOG_PAGE - (Offset - Page) < 0x30)
    {
        Page += LOG_PAGE;
        if (Page >= LogSize)
        {
            Page = 4 * LOG_PAGE;
            Seq++;
        }
        Offset = Page + 0x40;
    }
    return (Seq << OffsetBits) | (Offset >> 3);
}

#endif /* LFS_COMMON_H */
