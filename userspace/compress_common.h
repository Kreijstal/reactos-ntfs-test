/*
 * Compressed-stream helpers shared by the compression tests: a volume
 * formatted by ntfslib's NtfsFormat, mounted by the driver (ntfs_fixture),
 * files made compressed with FSCTL_SET_COMPRESSION and read/written through
 * the driver's IRP_MJ_READ / IRP_MJ_WRITE.
 */
#ifndef COMPRESS_COMMON_H
#define COMPRESS_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

static NTSTATUS
CcCreateCompressed(PNTFS_FIXTURE Fix, PCWSTR Path, PFILE_OBJECT *F)
{
    USHORT Format = COMPRESSION_FORMAT_DEFAULT;
    NTSTATUS Status = NtfsFixtureCreateFile(Fix, Path, FILE_NON_DIRECTORY_FILE, F);

    if (!NT_SUCCESS(Status))
        return Status;
    Status = NtfsFixtureFsctl(Fix, *F, FSCTL_SET_COMPRESSION, &Format, sizeof(Format), NULL, 0, NULL);
    if (!NT_SUCCESS(Status))
        NtfsFixtureClose(Fix, *F);
    return Status;
}

/* The unnamed $DATA of the file behind F as the disk has it: its attribute
 * flags, compression unit, and the LCN of VCN Vcn (-1 for a hole). */
static NTSTATUS
CcDataLayout(PNTFS_FIXTURE Fix, PFILE_OBJECT F, ULONGLONG Vcn, PUSHORT Flags, PUCHAR Unit,
             PLONGLONG Lcn, PULONGLONG Allocated)
{
    PDEVICE_EXTENSION Vcb = Fix->Vcb;
    PFILE_RECORD_HEADER Rec = malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    PNTFS_ATTR_CONTEXT Ctx = NULL;
    LONGLONG Count;
    NTSTATUS Status;

    Status = ReadFileRecord(Vcb, NtfsFixtureFcb(F)->MFTIndex, Rec);
    if (NT_SUCCESS(Status))
        Status = FindAttribute(Vcb, Rec, AttributeData, L"", 0, &Ctx, NULL);
    if (NT_SUCCESS(Status))
    {
        if (Flags) *Flags = Ctx->pRecord->Flags;
        if (!Ctx->pRecord->IsNonResident)
        {
            if (Unit) *Unit = 0;
            if (Lcn) *Lcn = -2;
            if (Allocated) *Allocated = 0;
        }
        else
        {
            if (Unit) *Unit = Ctx->pRecord->NonResident.CompressionUnit;
            if (Allocated) *Allocated = Ctx->pRecord->NonResident.CompressedSize;
            if (Lcn && (!FsRtlLookupLargeMcbEntry(&Ctx->DataRunsMCB, Vcn, Lcn, &Count, NULL, NULL, NULL) ||
                        *Lcn < 0))
                *Lcn = -1;
        }
        ReleaseAttributeContext(Ctx);
    }
    free(Rec);
    return Status;
}

static NTSTATUS
CcEndOfFile(PNTFS_FIXTURE Fix, PFILE_OBJECT F, PLONGLONG Eof)
{
    FILE_STANDARD_INFORMATION Std;
    NTSTATUS Status = NtfsFixtureQueryInformation(Fix, F, FileStandardInformation, &Std, sizeof(Std), NULL);
    if (NT_SUCCESS(Status))
        *Eof = Std.EndOfFile.QuadPart;
    return Status;
}

static int
ExpectEqual(const void *Actual, const void *Expected, size_t Length, const char *Label)
{
    if (memcmp(Actual, Expected, Length) != 0)
    {
        size_t i;
        const UCHAR *A = Actual, *E = Expected;
        fprintf(stderr, "FAIL: %s mismatch\n", Label);
        for (i = 0; i < Length; i++)
        {
            if (A[i] != E[i])
            {
                fprintf(stderr, "  first diff at byte %zu: got 0x%02x expected 0x%02x\n", i, A[i], E[i]);
                break;
            }
        }
        return 0;
    }
    return 1;
}

#endif /* COMPRESS_COMMON_H */
