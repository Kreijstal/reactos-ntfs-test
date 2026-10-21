/*
 * Hard-link helpers shared by the link-group tests (test_hardlink_groups,
 * test_pacman_linkgroups, test_attrlist_nonresident, test_hl2_poisoned,
 * test_hlt_delete).  Names are made and removed the way a user does it,
 * through the driver's dispatch routines (ntfs_fixture):
 *   create  IRP_MJ_CREATE FILE_CREATE in the root
 *   link    IRP_MJ_SET_INFORMATION FileLinkInformation on an open handle of
 *           the target, the new name in the same directory
 *   delete  open the name with DELETE, FileDispositionInformation TRUE,
 *           cleanup + close (the link -- or the file with its last link --
 *           goes at cleanup)
 * and the on-disk result is read back from the file records.
 */
#ifndef HL_COMMON_H
#define HL_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

#define HL_FRH_IN_USE 0x0001

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void
AsciiToW(WCHAR *dst, const char *src)
{
    while ((*dst++ = (WCHAR)(UCHAR)*src++) != 0)
        ;
}

/* "\\dir\\name" from ASCII. */
static void
HlPath(WCHAR *Out, const char *Dir, const char *Name)
{
    char Full[300];
    snprintf(Full, sizeof(Full), "%s\\%s", Dir, Name);
    AsciiToW(Out, Full);
}

static NTSTATUS
HlCreateFile(PNTFS_FIXTURE Fix, const char *Dir, const char *Name, PULONGLONG MftIndex,
             const void *Data, ULONG DataLength)
{
    WCHAR Path[300];
    PFILE_OBJECT F;
    ULONG_PTR Done;
    NTSTATUS Status;

    HlPath(Path, Dir, Name);
    Status = NtfsFixtureCreateFile(Fix, Path, FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    *MftIndex = NtfsFixtureFcb(F)->MFTIndex;
    if (DataLength != 0)
    {
        Status = NtfsFixtureWrite(Fix, F, 0, Data, DataLength, FALSE, &Done);
        if (NT_SUCCESS(Status) && Done != DataLength)
            Status = STATUS_UNSUCCESSFUL;
    }
    NtfsFixtureClose(Fix, F);
    return Status;
}

static NTSTATUS
HlCreateDirectory(PNTFS_FIXTURE Fix, const char *Path)
{
    WCHAR W[300];
    PFILE_OBJECT F;
    NTSTATUS Status;

    AsciiToW(W, Path);
    Status = NtfsFixtureCreateFile(Fix, W, FILE_DIRECTORY_FILE, &F);
    if (NT_SUCCESS(Status))
        NtfsFixtureClose(Fix, F);
    return Status;
}

/* A new name Link for the file named Target, in the same directory. */
static NTSTATUS
HlAddLink(PNTFS_FIXTURE Fix, const char *Dir, const char *Target, const char *Link)
{
    UCHAR Buf[sizeof(FILE_LINK_INFORMATION) + 600];
    PFILE_LINK_INFORMATION Info = (PVOID)Buf;
    WCHAR Path[300];
    PFILE_OBJECT F;
    NTSTATUS Status;
    ULONG n = 0;

    HlPath(Path, Dir, Target);
    Status = NtfsFixtureOpen(Fix, Path, FILE_NON_DIRECTORY_FILE, &F);
    if (!NT_SUCCESS(Status))
        return Status;
    memset(Buf, 0, sizeof(Buf));
    while (Link[n])
    {
        Info->FileName[n] = (WCHAR)(UCHAR)Link[n];
        n++;
    }
    Info->FileNameLength = n * sizeof(WCHAR);
    Info->ReplaceIfExists = FALSE;
    Info->RootDirectory = NULL;
    Status = NtfsFixtureSetInformation(Fix, F, FileLinkInformation, Info,
                                       FIELD_OFFSET(FILE_LINK_INFORMATION, FileName) + Info->FileNameLength,
                                       NULL, FALSE);
    NtfsFixtureClose(Fix, F);
    return Status;
}

/* Deletes one name. */
static NTSTATUS
HlDeleteName(PNTFS_FIXTURE Fix, const char *Dir, const char *Name)
{
    FILE_DISPOSITION_INFORMATION Disp;
    WCHAR Path[300];
    PFILE_OBJECT F;
    NTSTATUS Status, CloseStatus;

    HlPath(Path, Dir, Name);
    Status = NtfsFixtureCreate(Fix, NULL, Path, DELETE | SYNCHRONIZE, 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                               FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    Disp.DeleteFile = TRUE;
    Status = NtfsFixtureSetInformation(Fix, F, FileDispositionInformation, &Disp, sizeof(Disp),
                                       NULL, FALSE);
    CloseStatus = NtfsFixtureClose(Fix, F);
    return NT_SUCCESS(Status) ? CloseStatus : Status;
}

static NTSTATUS
HlOpenName(PNTFS_FIXTURE Fix, const char *Dir, const char *Name, PULONGLONG MftIndex)
{
    WCHAR Path[300];
    PFILE_OBJECT F;
    NTSTATUS Status;

    HlPath(Path, Dir, Name);
    Status = NtfsFixtureCreate(Fix, NULL, Path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                               FILE_SYNCHRONOUS_IO_NONALERT, &F, NULL);
    if (!NT_SUCCESS(Status))
        return Status;
    if (MftIndex)
        *MftIndex = NtfsFixtureFcb(F)->MFTIndex;
    NtfsFixtureClose(Fix, F);
    return Status;
}

/* LinkCount and flags of the base record, from the disk. */
static USHORT
HlLinkCount(PNTFS_FIXTURE Fix, ULONGLONG MftIndex, USHORT *Flags)
{
    PDEVICE_EXTENSION Vcb = Fix->Vcb;
    PFILE_RECORD_HEADER FR = malloc(Vcb->NtfsInfo.BytesPerFileRecord);
    USHORT Lc = 0xFFFF;

    ULONGLONG Byte = MftIndex * Vcb->NtfsInfo.BytesPerFileRecord;
    LONGLONG Lcn, Count;

    /* The raw record, located through $MFT's own runs: a freed record is
     * still readable, and a freed record is what the delete checks look
     * at.  LinkCount and Flags sit before the first update-sequence slot. */
    if (FsRtlLookupLargeMcbEntry(&Vcb->MFTContext->DataRunsMCB, Byte / Vcb->NtfsInfo.BytesPerCluster,
                                 &Lcn, &Count, NULL, NULL, NULL) && Lcn >= 0 &&
        NT_SUCCESS(NtfsFixtureReadRaw(Fix, Lcn * Vcb->NtfsInfo.BytesPerCluster +
                                      Byte % Vcb->NtfsInfo.BytesPerCluster, FR,
                                      min(Vcb->NtfsInfo.BytesPerFileRecord, Vcb->NtfsInfo.BytesPerCluster))))
    {
        Lc = FR->LinkCount;
        if (Flags)
            *Flags = FR->Flags;
    }
    free(FR);
    return Lc;
}

/* Walks one record's attributes: checks the record shape (AttributeEnd at
 * BytesInUse-8, BytesInUse within the record) and counts its non-DOS
 * $FILE_NAMEs. */
static ULONG
HlWalkRecord(PFILE_RECORD_HEADER FR, ULONG RecordSize, const char *Tag, PBOOLEAN HasList)
{
    PNTFS_ATTR_RECORD Attr;
    ULONG Count = 0;

    CHECK(FR->BytesInUse <= RecordSize, "%s: BytesInUse %u > record size", Tag, FR->BytesInUse);
    Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)FR + FR->AttributeOffset);
    while (Attr->Type != AttributeEnd && Attr->Length > 0 &&
           (ULONG_PTR)Attr < (ULONG_PTR)FR + FR->BytesInUse)
    {
        if (Attr->Type == AttributeFileName && !Attr->IsNonResident)
        {
            PFILENAME_ATTRIBUTE Fn = (PFILENAME_ATTRIBUTE)((ULONG_PTR)Attr + Attr->Resident.ValueOffset);
            if (Fn->NameType != NTFS_FILE_NAME_DOS)
                Count++;
        }
        if (Attr->Type == AttributeAttributeList && HasList)
            *HasList = TRUE;
        Attr = (PNTFS_ATTR_RECORD)((ULONG_PTR)Attr + Attr->Length);
    }
    CHECK(Attr->Type == AttributeEnd, "%s: attribute walk did not end at AttributeEnd", Tag);
    CHECK((ULONG_PTR)Attr - (ULONG_PTR)FR + 2 * sizeof(ULONG) == FR->BytesInUse,
          "%s: END marker at %u but BytesInUse=%u", Tag, (ULONG)((ULONG_PTR)Attr - (ULONG_PTR)FR),
          FR->BytesInUse);
    return Count;
}

/* Non-DOS $FILE_NAMEs across the base record and its attribute-list
 * extension records; the shape of every record is checked on the way. */
static ULONG
HlCountNames(PNTFS_FIXTURE Fix, ULONGLONG MftIndex, const char *Tag)
{
    PDEVICE_EXTENSION Vcb = Fix->Vcb;
    ULONG Size = Vcb->NtfsInfo.BytesPerFileRecord;
    PFILE_RECORD_HEADER FR = malloc(Size), CR = malloc(Size);
    PNTFS_ATTRIBUTE_LIST_ITEM List = NULL, It;
    ULONGLONG Seen[256];
    ULONG Count = 0, ListLength = 0, NSeen = 0, i, Off;
    BOOLEAN HasList = FALSE;

    if (!NT_SUCCESS(ReadFileRecord(Vcb, MftIndex, FR)))
    {
        free(FR);
        free(CR);
        return 0;
    }
    Count = HlWalkRecord(FR, Size, Tag, &HasList);
    if (HasList && NT_SUCCESS(NtfsReadAttributeList(Vcb, FR, &List, &ListLength)))
    {
        for (Off = 0; Off + (FIELD_OFFSET(NTFS_ATTRIBUTE_LIST_ITEM, Instance) + sizeof(USHORT)) <= ListLength; Off += It->Length)
        {
            ULONGLONG Rec;
            It = (PNTFS_ATTRIBUTE_LIST_ITEM)((PUCHAR)List + Off);
            if (It->Length == 0)
                break;
            Rec = It->MFTIndex & NTFS_MFT_MASK;
            if (Rec == MftIndex)
                continue;
            for (i = 0; i < NSeen && Seen[i] != Rec; i++)
                ;
            if (i < NSeen || NSeen == 256)
                continue;
            Seen[NSeen++] = Rec;
            if (NT_SUCCESS(ReadFileRecord(Vcb, Rec, CR)))
                Count += HlWalkRecord(CR, Size, Tag, NULL);
        }
        ExFreePoolWithTag(List, TAG_NTFS);
    }
    free(CR);
    free(FR);
    return Count;
}

/* Reads directory Dir the way readdir does (FileNamesInformation, one
 * restart then until STATUS_NO_MORE_FILES) and keeps, in order, the names
 * starting with one of Prefixes.  Returns how many, -1 on failure. */
static int
HlEnumDir(PNTFS_FIXTURE Fix, const char *Dir, char (*Out)[64], int Max,
          const char **Prefixes, int NPrefixes)
{
    UCHAR Buf[4096];
    WCHAR Path[300];
    PFILE_OBJECT D;
    BOOLEAN Restart = TRUE;
    NTSTATUS Status;
    int n = 0;

    AsciiToW(Path, Dir[0] ? Dir : "\\");
    Status = NtfsFixtureOpen(Fix, Path, FILE_DIRECTORY_FILE, &D);
    if (!NT_SUCCESS(Status))
        return -1;
    for (;;)
    {
        PFILE_NAMES_INFORMATION E = (PVOID)Buf;
        ULONG_PTR Got = 0;

        Status = NtfsFixtureQueryDirectory(Fix, D, FileNamesInformation, NULL, Restart, FALSE,
                                           Buf, sizeof(Buf), &Got);
        Restart = FALSE;
        if (Status == STATUS_NO_MORE_FILES)
            break;
        if (!NT_SUCCESS(Status))
        {
            n = -1;
            break;
        }
        for (;;)
        {
            char Name[64];
            ULONG k, Len = E->FileNameLength / sizeof(WCHAR);
            int p;

            for (k = 0; k < Len && k < 63; k++)
                Name[k] = (char)E->FileName[k];
            Name[k] = 0;
            for (p = 0; p < NPrefixes; p++)
            {
                if (!strncmp(Name, Prefixes[p], strlen(Prefixes[p])))
                {
                    if (n < Max)
                        strcpy(Out[n], Name);
                    n++;
                    break;
                }
            }
            if (E->NextEntryOffset == 0)
                break;
            E = (PVOID)((PUCHAR)E + E->NextEntryOffset);
        }
    }
    NtfsFixtureClose(Fix, D);
    return n;
}

#endif /* HL_COMMON_H */
