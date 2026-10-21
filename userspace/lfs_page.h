/*
 * A $LogFile record page as recovery reads it.
 *
 * Records are packed into the tail page, the last page in use, which the
 * writer never writes in place until it is full: forces write it to the two
 * tail-copy pages after the restart pages (log pages 2 and 3), in turn.  A
 * tail copy names the page it copies in Header.Lsn (LFS's Copy.FileOffset)
 * and its last record in LastEndLsn.  The version of a page that holds the
 * newest record holds every record of the others.
 */
#ifndef LFS_PAGE_H
#define LFS_PAGE_H

#include <string.h>

#define LFS_PAGE_BYTES 4096

/* Undoes the update sequence array of a copy of a record page; FALSE when
 * it is not an RCRD page or a sector fails it (a torn write). */
static int
LfsUnfixPage(const unsigned char *Raw, unsigned char *Out, unsigned Sector)
{
    unsigned short UsaOffset, UsaCount, i;

    memcpy(Out, Raw, LFS_PAGE_BYTES);
    if (memcmp(Out, "RCRD", 4) != 0)
        return 0;
    memcpy(&UsaOffset, Out + 4, 2);
    memcpy(&UsaCount, Out + 6, 2);
    if (UsaCount != LFS_PAGE_BYTES / Sector + 1 || UsaOffset + 2u * UsaCount > 0x40)
        return 0;
    for (i = 1; i < UsaCount; i++)
    {
        if (memcmp(Out + i * Sector - 2, Out + UsaOffset, 2) != 0)
            return 0;
        memcpy(Out + i * Sector - 2, Out + UsaOffset + 2 * i, 2);
    }
    return 1;
}

/* The newest valid version of the record page at Offset, from the raw page
 * there and the two raw tail-copy pages: unfixed into Out, its last LSN in
 * *LastLsn.  0 when no version is valid. */
static int
LfsNewestPage(const unsigned char *Real, const unsigned char *Copy0, const unsigned char *Copy1,
              unsigned Offset, unsigned Sector, unsigned char *Out, unsigned long long *LastLsn)
{
    static unsigned char Try[LFS_PAGE_BYTES];
    const unsigned char *Copies[2];
    unsigned long long Key, Best = 0;
    int Found = 0, k;

    Copies[0] = Copy0;
    Copies[1] = Copy1;
    if (LfsUnfixPage(Real, Out, Sector))
    {
        memcpy(&Best, Out + 0x08, 8);
        Found = 1;
    }
    for (k = 0; k < 2; k++)
    {
        unsigned long long Names;
        unsigned Flags;

        if (Copies[k] == NULL || !LfsUnfixPage(Copies[k], Try, Sector))
            continue;
        memcpy(&Names, Try + 0x08, 8);
        memcpy(&Flags, Try + 0x10, 4);
        memcpy(&Key, Try + 0x20, 8);
        if (Names != Offset || !(Flags & 1) || Key == 0 || (Found && Key <= Best))
            continue;
        memcpy(Out, Try, LFS_PAGE_BYTES);
        Best = Key;
        Found = 1;
    }
    if (LastLsn != NULL)
        *LastLsn = Best;
    return Found;
}

#endif /* LFS_PAGE_H */
