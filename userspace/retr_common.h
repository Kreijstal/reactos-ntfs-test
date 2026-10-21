/*
 * Retrieval-pointer helpers: files whose clusters carry a tag (file id and
 * VCN in every byte quad), written through the driver, and checks that every
 * extent FSCTL_GET_RETRIEVAL_POINTERS reports points at the clusters that
 * really hold those VCNs (read raw from the volume).
 */
#ifndef RETR_COMMON_H
#define RETR_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

static NTFS_FIXTURE Fix;
static ULONG Cluster;

/* Path + ".blk" */
static void
swprintf_fixture(PWCHAR Out, PCWSTR Path)
{
    static const WCHAR Suffix[] = L".blk";
    ULONG n = 0, i;
    while (Path[n]) { Out[n] = Path[n]; n++; }
    for (i = 0; i < 5; i++) Out[n + i] = Suffix[i];
}

static void
TagCluster(PUCHAR Buf, ULONG FileId, ULONGLONG Vcn)
{
    ULONG i;
    for (i = 0; i + 8 <= Cluster; i += 8)
    {
        *(PULONG)(Buf + i) = 0x52545200 | FileId;     /* 'RTR' + id */
        *(PULONG)(Buf + i + 4) = (ULONG)Vcn;
    }
}

static NTSTATUS
WriteTagged(PFILE_OBJECT F, ULONG FileId, ULONGLONG FirstVcn, ULONG Count)
{
    PUCHAR Buf = malloc((SIZE_T)Count * Cluster);
    ULONG_PTR Done;
    NTSTATUS Status;
    ULONG i;

    for (i = 0; i < Count; i++)
        TagCluster(Buf + (SIZE_T)i * Cluster, FileId, FirstVcn + i);
    Status = NtfsFixtureWrite(&Fix, F, (LONGLONG)FirstVcn * Cluster, Buf, Count * Cluster, TRUE, &Done);
    if (NT_SUCCESS(Status) && Done != Count * Cluster)
        Status = STATUS_UNSUCCESSFUL;
    free(Buf);
    return Status;
}

/* Closes the file and opens it again by its path: cleanup gives back the
 * allocation an extending write reserved ahead, so the map is of the
 * clusters the data holds. */
static NTSTATUS
Settle(PFILE_OBJECT *F)
{
    WCHAR Path[300];
    size_t n = 0;
    PCWSTR P = NtfsFixtureFcb(*F)->PathName;

    while (P[n] && n < 299) { Path[n] = P[n]; n++; }
    Path[n] = 0;
    NtfsFixtureClose(&Fix, *F);
    *F = NULL;
    return NtfsFixtureCreate(&Fix, NULL, Path, FILE_ALL_ACCESS, 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                             FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING | FILE_SYNCHRONOUS_IO_NONALERT,
                             F, NULL);
}

static NTSTATUS
GetPointers(PFILE_OBJECT F, LONGLONG StartingVcn, PRETRIEVAL_POINTERS_BUFFER Out, ULONG Length,
            PULONG Returned)
{
    STARTING_VCN_INPUT_BUFFER In;
    ULONG_PTR R = 0;
    NTSTATUS Status;

    In.StartingVcn.QuadPart = StartingVcn;
    Status = NtfsFixtureFsctl(&Fix, F, FSCTL_GET_RETRIEVAL_POINTERS, &In, sizeof(In), Out, Length, &R);
    if (Returned)
        *Returned = (ULONG)R;
    return Status;
}

/* LCN that VCN Vcn has in a retrieval map (-1 hole, -2 not in the map). */
static LONGLONG
MapVcn(PRETRIEVAL_POINTERS_BUFFER Rp, LONGLONG Vcn)
{
    LONGLONG Start = Rp->StartingVcn.QuadPart;
    ULONG i;

    for (i = 0; i < Rp->ExtentCount; i++)
    {
        if (Vcn >= Start && Vcn < Rp->Extents[i].NextVcn.QuadPart)
            return Rp->Extents[i].Lcn.QuadPart < 0 ? -1 : Rp->Extents[i].Lcn.QuadPart + (Vcn - Start);
        Start = Rp->Extents[i].NextVcn.QuadPart;
    }
    return -2;
}

/* Every real extent of the map holds the tagged clusters of its VCNs. */
static int
MapMatchesDisk(PRETRIEVAL_POINTERS_BUFFER Rp, ULONG FileId, const char *Label)
{
    PUCHAR Got = malloc(Cluster), Want = malloc(Cluster);
    LONGLONG Start = Rp->StartingVcn.QuadPart, Vcn;
    int ok = 1;
    ULONG i;

    for (i = 0; i < Rp->ExtentCount && ok; i++)
    {
        for (Vcn = Start; Vcn < Rp->Extents[i].NextVcn.QuadPart && Rp->Extents[i].Lcn.QuadPart >= 0; Vcn++)
        {
            LONGLONG Lcn = Rp->Extents[i].Lcn.QuadPart + (Vcn - Start);
            TagCluster(Want, FileId, (ULONGLONG)Vcn);
            if (!NT_SUCCESS(NtfsFixtureReadRaw(&Fix, Lcn * Cluster, Got, Cluster)) ||
                memcmp(Got, Want, Cluster) != 0)
            {
                fprintf(stderr, "FAIL: %s: VCN %lld -> LCN %lld does not hold that VCN's data\n",
                        Label, (long long)Vcn, (long long)Lcn);
                ok = 0;
                break;
            }
        }
        Start = Rp->Extents[i].NextVcn.QuadPart;
    }
    free(Got);
    free(Want);
    return ok;
}

static NTSTATUS
MakeSparse(PFILE_OBJECT F)
{
    FILE_SET_SPARSE_BUFFER Sparse;
    Sparse.SetSparse = TRUE;
    return NtfsFixtureFsctl(&Fix, F, FSCTL_SET_SPARSE, &Sparse, sizeof(Sparse), NULL, 0, NULL);
}

static NTSTATUS
SetEof(PFILE_OBJECT F, LONGLONG Eof)
{
    FILE_END_OF_FILE_INFORMATION Info;
    Info.EndOfFile.QuadPart = Eof;
    return NtfsFixtureSetInformation(&Fix, F, FileEndOfFileInformation, &Info, sizeof(Info), NULL, FALSE);
}

static NTSTATUS
MountFresh(const char *Img)
{
    NTSTATUS Status;

    if (NtfsFixtureFormat(Img, 64ULL << 20, 512, 4096, NULL) != 0)
        return STATUS_UNSUCCESSFUL;
    Status = NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (NT_SUCCESS(Status))
        Cluster = Fix.Vcb->NtfsInfo.BytesPerCluster;
    return Status;
}

/* File A: 4 clusters, then 6 more after another file took the next cluster:
 * two extents. */
static NTSTATUS
MakeFragmented(PCWSTR Path, ULONG FileId, PFILE_OBJECT *F)
{
    PFILE_OBJECT Blocker;
    WCHAR BlockerPath[64];
    NTSTATUS Status;

    swprintf_fixture(BlockerPath, Path);
    Status = NtfsFixtureCreateFile(&Fix, Path, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING, F);
    if (NT_SUCCESS(Status))
        Status = WriteTagged(*F, FileId, 0, 4);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureCreateFile(&Fix, BlockerPath, FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING,
                                       &Blocker);
    if (NT_SUCCESS(Status))
    {
        Status = WriteTagged(Blocker, 0xFF, 0, 1);
        NtfsFixtureClose(&Fix, Blocker);   /* its reservation goes back */
    }
    if (NT_SUCCESS(Status))
        Status = WriteTagged(*F, FileId, 4, 6);
    if (NT_SUCCESS(Status))
        Status = Settle(F);
    return Status;
}

#endif /* RETR_COMMON_H */
