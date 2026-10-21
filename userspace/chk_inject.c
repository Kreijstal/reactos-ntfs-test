/*
 * chk_inject - NTFS corruption injector library (test harness only)
 *
 * Reuses the chkdsk core substrate (chk_read_boot/chk_load_mft/chk_read_record
 * /chk_stream_io/chk_find_attr/...) to locate structures, then writes precise
 * corruption.  Writes that land inside USA-protected buffers re-stamp fixups
 * where the corruption is meant to be structural-yet-readable (index blocks),
 * and deliberately do NOT where torn state is the point (magic smash).
 */

#include <stdio.h>
#include <string.h>

#include "chk_inject.h"

static int inj_setup(const MKNTFS_IO *io, CHK_CTX *c)
{
    NTFS_CHK_RESULT tmp;
    memset(c, 0, sizeof(*c));
    memset(&tmp, 0, sizeof(tmp));
    c->Io = io;
    if (chk_read_boot(c, &tmp) != 0)
        return -1;
    return chk_load_mft(c, &tmp);
}

/* Read + fixup a record into a fresh buffer; caller frees. */
static UCHAR *inj_get_record(CHK_CTX *c, ULONG recno)
{
    UCHAR *rec = (UCHAR *)malloc(c->MftRecordSize);
    if (!rec)
        return NULL;
    if (chk_read_record(c, recno, rec) != 0 ||
        *(ULONG *)rec != NRH_FILE_TYPE ||
        chk_apply_fixups(rec, c->MftRecordSize, c->BytesPerSector) != 0)
        { free(rec); return NULL; }
    return rec;
}

static int inj_put_record(CHK_CTX *c, ULONG recno, UCHAR *rec)
{
    chk_stamp_fixups(rec, c->MftRecordSize, c->BytesPerSector);
    return chk_write_record(c, recno, rec);
}

static int inj_name_eq(const FILE_NAME_ATTR *fn, const char *name)
{
    ULONG i, len = 0;
    while (name[len])
        len++;
    if (fn->FileNameLength != len)
        return 0;
    for (i = 0; i < len; i++)
        if (fn->FileName[i] != (WCHAR)(UCHAR)name[i])
            return 0;
    return 1;
}

long inj_find_by_name(const MKNTFS_IO *io, const char *name,
                      ULONGLONG *parentRefOut)
{
    CHK_CTX c;
    UCHAR *rec;
    ULONG recno, off;
    long found = -1;

    if (inj_setup(io, &c) != 0)
        return -1;
    rec = (UCHAR *)malloc(c.MftRecordSize);
    if (!rec)
        return -1;

    for (recno = 0; recno < c.RecordCount && found < 0; recno++)
    {
        FILE_RECORD_HEADER *h = (FILE_RECORD_HEADER *)rec;
        if (chk_read_record(&c, recno, rec) != 0 ||
            *(ULONG *)rec != NRH_FILE_TYPE ||
            chk_apply_fixups(rec, c.MftRecordSize, c.BytesPerSector) != 0)
            continue;
        if (!(h->Flags & FRH_IN_USE))
            continue;

        off = h->AttributeOffset;
        while (off + 8 <= c.MftRecordSize)
        {
            ATTR_RECORD *a = (ATTR_RECORD *)(rec + off);
            if (a->Type == AT_END || a->Length == 0 ||
                off + a->Length > c.MftRecordSize)
                break;
            if (a->Type == AT_FILE_NAME && !a->NonResident)
            {
                FILE_NAME_ATTR *fn =
                    (FILE_NAME_ATTR *)(rec + off + a->Resident.ValueOffset);
                if (inj_name_eq(fn, name))
                {
                    if (parentRefOut)
                        *parentRefOut = fn->ParentDirectory;
                    found = (long)recno;
                    break;
                }
            }
            off += a->Length;
        }
    }

    free(rec);
    return found;
}

/* ---- index helpers ---- */

typedef struct _INJ_INDEX {
    CHK_CTX    c;
    UCHAR     *dirRecBuf;
    CHK_RUN    iaRuns[CHK_MAX_RUNS];
    int        iaRunCount;
    ULONG      blockSize;
    ULONGLONG  totalBlocks;
} INJ_INDEX;

static const WCHAR inj_I30[4] = { '$', 'I', '3', '0' };

static int inj_index_setup(const MKNTFS_IO *io, ULONG dirRec, INJ_INDEX *x)
{
    ULONG irOff, iaOff;
    ATTR_RECORD *ir;
    INDEX_ROOT *root;
    ULONGLONG iaSize = 0;

    memset(x, 0, sizeof(*x));
    if (inj_setup(io, &x->c) != 0)
        return -1;
    x->dirRecBuf = inj_get_record(&x->c, dirRec);
    if (!x->dirRecBuf)
        return -1;

    irOff = chk_find_attr(&x->c, x->dirRecBuf, AT_INDEX_ROOT, inj_I30, 4);
    if (!irOff)
        return -1;
    ir = (ATTR_RECORD *)(x->dirRecBuf + irOff);
    root = (INDEX_ROOT *)(x->dirRecBuf + irOff + ir->Resident.ValueOffset);
    x->blockSize = root->IndexBlockSize ? root->IndexBlockSize
                                        : x->c.IndexRecordSize;

    iaOff = chk_find_attr(&x->c, x->dirRecBuf, AT_INDEX_ALLOCATION, inj_I30, 4);
    if (iaOff)
    {
        ATTR_RECORD *ia = (ATTR_RECORD *)(x->dirRecBuf + iaOff);
        if (ia->NonResident)
        {
            x->iaRunCount = chk_decode_runs(
                x->dirRecBuf + iaOff + ia->NR.MappingPairsOffset,
                x->dirRecBuf + iaOff + ia->Length,
                x->iaRuns, CHK_MAX_RUNS);
            iaSize = (ULONGLONG)ia->NR.DataSize;
        }
    }
    x->totalBlocks = x->blockSize ? iaSize / x->blockSize : 0;
    return 0;
}

int inj_delete_index_entry(const MKNTFS_IO *io, ULONG dirRec, const char *name)
{
    INJ_INDEX x;
    ULONGLONG blk;
    int rc = -1;

    if (inj_index_setup(io, dirRec, &x) != 0)
        goto out;
    if (x.iaRunCount <= 0)
        goto out;

    for (blk = 0; blk < x.totalBlocks && rc != 0; blk++)
    {
        UCHAR *block = (UCHAR *)malloc(x.blockSize);
        INDEX_BUFFER *ib = (INDEX_BUFFER *)block;

        if (!block)
            break;
        if (chk_stream_io(io, x.iaRuns, (ULONG)x.iaRunCount,
                          x.c.BytesPerCluster, blk * (ULONGLONG)x.blockSize,
                          block, x.blockSize, 0) == 0 &&
            ib->Magic == NRH_INDX_TYPE &&
            chk_apply_fixups(block, x.blockSize, x.c.BytesPerSector) == 0)
        {
            UCHAR *base = (UCHAR *)&ib->Header;
            ULONG eoff = ib->Header.EntriesOffset;
            ULONG limit = ib->Header.IndexLength;

            while (eoff + sizeof(INDEX_ENTRY) <= limit)
            {
                INDEX_ENTRY *e = (INDEX_ENTRY *)(base + eoff);
                if (e->Length < sizeof(INDEX_ENTRY) || eoff + e->Length > limit)
                    break;
                if (e->Flags & INDEX_ENTRY_END)
                    break;
                if (!(e->Flags & INDEX_ENTRY_NODE))
                {
                    FILE_NAME_ATTR *key =
                        (FILE_NAME_ATTR *)((UCHAR *)e + 0x10);
                    if (e->KeyLength >= 0x42 && inj_name_eq(key, name))
                    {
                        ULONG entryLen = e->Length;
                        memmove(base + eoff, base + eoff + entryLen,
                                limit - eoff - entryLen);
                        ib->Header.IndexLength -= entryLen;
                        chk_stamp_fixups(block, x.blockSize,
                                         x.c.BytesPerSector);
                        rc = (chk_stream_io(io, x.iaRuns,
                                            (ULONG)x.iaRunCount,
                                            x.c.BytesPerCluster,
                                            blk * (ULONGLONG)x.blockSize,
                                            block, x.blockSize, 1) == 0)
                                 ? 0 : -1;
                        break;
                    }
                }
                eoff += e->Length;
            }
        }
        free(block);
    }

out:
    free(x.dirRecBuf);
    return rc;
}

int inj_zero_indx_block(const MKNTFS_IO *io, ULONG dirRec, ULONG blockIdx)
{
    INJ_INDEX x;
    UCHAR *zero;
    int rc = -1;

    if (inj_index_setup(io, dirRec, &x) != 0)
        goto out;
    if (x.iaRunCount <= 0 || blockIdx >= x.totalBlocks)
        goto out;
    zero = (UCHAR *)calloc(1, x.blockSize);
    if (!zero)
        goto out;
    rc = chk_stream_io(io, x.iaRuns, (ULONG)x.iaRunCount, x.c.BytesPerCluster,
                       (ULONGLONG)blockIdx * x.blockSize, zero, x.blockSize, 1);
    free(zero);
out:
    free(x.dirRecBuf);
    return rc;
}

int inj_corrupt_index_root(const MKNTFS_IO *io, ULONG dirRec)
{
    CHK_CTX c;
    UCHAR *rec;
    ULONG irOff;
    int rc = -1;

    if (inj_setup(io, &c) != 0)
        return -1;
    rec = inj_get_record(&c, dirRec);
    if (!rec)
        return -1;

    irOff = chk_find_attr(&c, rec, AT_INDEX_ROOT, inj_I30, 4);
    if (irOff)
    {
        ATTR_RECORD *ir = (ATTR_RECORD *)(rec + irOff);
        INDEX_ROOT *root =
            (INDEX_ROOT *)(rec + irOff + ir->Resident.ValueOffset);
        root->Header.EntriesOffset = 0xDEAD;   /* > IndexLength: invalid */
        rc = inj_put_record(&c, dirRec, rec);
    }
    free(rec);
    return rc;
}

int inj_bitmap_flip_run(const MKNTFS_IO *io, ULONGLONG lcn, ULONGLONG len,
                        int set)
{
    CHK_CTX c;
    UCHAR *rec;
    CHK_RUN runs[CHK_MAX_RUNS];
    int nruns;
    ULONGLONG i;
    int rc = -1;

    if (inj_setup(io, &c) != 0)
        return -1;
    rec = inj_get_record(&c, FILE_Bitmap);
    if (!rec)
        return -1;
    nruns = chk_find_data_runs(&c, rec, runs, CHK_MAX_RUNS, NULL);
    free(rec);
    if (nruns <= 0)
        return -1;

    for (i = 0; i < len; i++)
    {
        ULONGLONG bit = lcn + i;
        UCHAR b;
        if (chk_stream_io(io, runs, (ULONG)nruns, c.BytesPerCluster,
                          bit / 8, &b, 1, 0) != 0)
            return -1;
        if (set)
            b |= (UCHAR)(1u << (bit & 7));
        else
            b &= (UCHAR)~(1u << (bit & 7));
        if (chk_stream_io(io, runs, (ULONG)nruns, c.BytesPerCluster,
                          bit / 8, &b, 1, 1) != 0)
            return -1;
    }
    rc = 0;
    return rc;
}

int inj_set_linkcount(const MKNTFS_IO *io, ULONG recno, USHORT newCount)
{
    CHK_CTX c;
    UCHAR *rec;
    int rc;

    if (inj_setup(io, &c) != 0)
        return -1;
    rec = inj_get_record(&c, recno);
    if (!rec)
        return -1;
    ((FILE_RECORD_HEADER *)rec)->LinkCount = newCount;
    rc = inj_put_record(&c, recno, rec);
    free(rec);
    return rc;
}

int inj_smash_magic(const MKNTFS_IO *io, ULONG recno)
{
    CHK_CTX c;
    UCHAR *raw;
    int rc = -1;

    if (inj_setup(io, &c) != 0)
        return -1;
    raw = (UCHAR *)malloc(c.MftRecordSize);
    if (!raw)
        return -1;
    /* raw read (no fixup): smash magic in place, leave tails torn-looking */
    if (chk_read_record(&c, recno, raw) == 0 && *(ULONG *)raw == NRH_FILE_TYPE)
    {
        raw[0] = 'X';
        rc = chk_write_record(&c, recno, raw);
    }
    free(raw);
    return rc;
}

int inj_crosslink(const MKNTFS_IO *io, ULONG ownerRec, ULONG victimRec)
{
    CHK_CTX c;
    UCHAR *own = NULL, *vic = NULL;
    CHK_RUN ownRuns[CHK_MAX_RUNS];
    ULONG vOff;
    int rc = -1, n;

    if (inj_setup(io, &c) != 0)
        return -1;
    own = inj_get_record(&c, ownerRec);
    vic = inj_get_record(&c, victimRec);
    if (!own || !vic)
        goto out;

    n = chk_find_data_runs(&c, own, ownRuns, CHK_MAX_RUNS, NULL);
    if (n <= 0 || ownRuns[0].Sparse)
        goto out;

    vOff = chk_find_attr(&c, vic, AT_DATA, NULL, 0);
    if (vOff)
    {
        ATTR_RECORD *va = (ATTR_RECORD *)(vic + vOff);
        if (va->NonResident)
        {
            /* re-point the victim's whole allocation at the owner's start */
            ULONGLONG clusters = va->NR.HighestVcn - va->NR.LowestVcn + 1;
            UCHAR runbuf[24];
            int rl = NtfsChkEncodeRun(runbuf, clusters,
                                     (LONGLONG)ownRuns[0].Lcn);
            ULONG avail = va->Length - va->NR.MappingPairsOffset;
            if ((ULONG)rl + 1 <= avail)
            {
                memset(vic + vOff + va->NR.MappingPairsOffset, 0, avail);
                memcpy(vic + vOff + va->NR.MappingPairsOffset, runbuf, rl);
                rc = inj_put_record(&c, victimRec, vic);
            }
        }
    }

out:
    free(own);
    free(vic);
    return rc;
}

int inj_flip_mft_bitmap_bit(const MKNTFS_IO *io, ULONG recno, int set)
{
    CHK_CTX c;
    UCHAR *rec;
    ULONG off;
    int rc = -1;

    if (inj_setup(io, &c) != 0)
        return -1;
    rec = inj_get_record(&c, FILE_MFT);
    if (!rec)
        return -1;

    off = chk_find_attr(&c, rec, AT_BITMAP, NULL, 0);
    if (off)
    {
        ATTR_RECORD *a = (ATTR_RECORD *)(rec + off);
        if (!a->NonResident)
        {
            /* Resident bitmap: flip the bit in place and re-stamp the record. */
            UCHAR *val = rec + off + a->Resident.ValueOffset;
            ULONG byteIdx = recno / 8;
            if (byteIdx < a->Resident.ValueLength)
            {
                if (set)
                    val[byteIdx] |= (UCHAR)(1u << (recno & 7));
                else
                    val[byteIdx] &= (UCHAR)~(1u << (recno & 7));
                rc = inj_put_record(&c, FILE_MFT, rec);
            }
        }
        else
        {
            /* Non-resident bitmap: flip via its runlist. */
            CHK_RUN runs[CHK_MAX_RUNS];
            int n = chk_decode_runs(rec + off + a->NR.MappingPairsOffset,
                                    rec + off + a->Length, runs, CHK_MAX_RUNS);
            if (n > 0)
            {
                UCHAR b;
                if (chk_stream_io(io, runs, (ULONG)n, c.BytesPerCluster,
                                  recno / 8, &b, 1, 0) == 0)
                {
                    if (set)
                        b |= (UCHAR)(1u << (recno & 7));
                    else
                        b &= (UCHAR)~(1u << (recno & 7));
                    if (chk_stream_io(io, runs, (ULONG)n, c.BytesPerCluster,
                                      recno / 8, &b, 1, 1) == 0)
                        rc = 0;
                }
            }
        }
    }
    free(rec);
    return rc;
}

int inj_break_fn_parent(const MKNTFS_IO *io, ULONG recno, ULONGLONG bogusRef)
{
    CHK_CTX c;
    UCHAR *rec;
    ULONG off;
    int rc = -1;

    if (inj_setup(io, &c) != 0)
        return -1;
    rec = inj_get_record(&c, recno);
    if (!rec)
        return -1;

    off = chk_find_attr(&c, rec, AT_FILE_NAME, NULL, 0);
    if (off)
    {
        ATTR_RECORD *a = (ATTR_RECORD *)(rec + off);
        FILE_NAME_ATTR *fn =
            (FILE_NAME_ATTR *)(rec + off + a->Resident.ValueOffset);
        fn->ParentDirectory = bogusRef;
        rc = inj_put_record(&c, recno, rec);
    }
    free(rec);
    return rc;
}

/* Read one raw $LogFile restart/log page (fixups NOT applied, so the caller
 * can inspect the on-disk 'RSTR' magic, USA and NTFS_LFS_RESTART_FLAG_CLEAN
 * exactly as they sit on disk).  pageIdx 0 and 1 are the two restart pages.
 * bufLen must be >= the log page size.  Returns the page size on success,
 * negative on failure. */
long inj_read_logfile_page(const MKNTFS_IO *io, ULONG pageIdx,
                           UCHAR *buf, ULONG bufLen)
{
    CHK_CTX c;
    UCHAR *rec;
    CHK_RUN runs[CHK_MAX_RUNS];
    ULONGLONG dataSize = 0;
    ULONG pageSize;
    int nruns;

    if (inj_setup(io, &c) != 0)
        return -1;
    rec = inj_get_record(&c, FILE_LogFile);
    if (!rec)
        return -1;
    nruns = chk_find_data_runs(&c, rec, runs, CHK_MAX_RUNS, &dataSize);
    free(rec);
    if (nruns <= 0 || dataSize == 0)
        return -1;

    pageSize = (c.BytesPerCluster > 4096) ? c.BytesPerCluster : 4096;
    if (bufLen < pageSize)
        return -1;
    if ((ULONGLONG)(pageIdx + 1) * pageSize > dataSize)
        return -1;

    if (chk_stream_io(io, runs, (ULONG)nruns, c.BytesPerCluster,
                      (ULONGLONG)pageIdx * pageSize, buf, pageSize, 0) != 0)
        return -1;
    return (long)pageSize;
}
