/*
 * chk_inject - NTFS corruption injector library (test harness only)
 *
 * Fabricates specific corruption classes on raw NTFS images so the chkdsk
 * detection/repair engine can be exercised.  Links against the chkdsk core
 * substrate (chkint.h) -- no duplicated NTFS parsing.
 *
 * All functions return 0 on success, negative on failure.
 */
#ifndef CHK_INJECT_H
#define CHK_INJECT_H

#include "chkint.h"

/* Find the first in-use record whose $FILE_NAME matches the ASCII name.
 * Returns record number or -1; parent ref (full, incl. seq) optionally out. */
long inj_find_by_name(const MKNTFS_IO *io, const char *name,
                      ULONGLONG *parentRefOut);

/* 1. Remove a name's INDEX_ENTRY from its (INDX-block) leaf: makes the
 *    target an orphan while its FILE record stays intact. */
int inj_delete_index_entry(const MKNTFS_IO *io, ULONG dirRec, const char *name);

/* 2. Zero an entire INDX block of a directory's $INDEX_ALLOCATION. */
int inj_zero_indx_block(const MKNTFS_IO *io, ULONG dirRec, ULONG blockIdx);

/* 3. Corrupt a directory's INDEX_ROOT header (bogus EntriesOffset). */
int inj_corrupt_index_root(const MKNTFS_IO *io, ULONG dirRec);

/* 4. Flip a run of $Bitmap bits (set=1 fabricates over-alloc on free
 *    clusters; set=0 fabricates under-alloc on used clusters). */
int inj_bitmap_flip_run(const MKNTFS_IO *io, ULONGLONG lcn, ULONGLONG len,
                        int set);

/* 5. Overwrite a record's header LinkCount. */
int inj_set_linkcount(const MKNTFS_IO *io, ULONG recno, USHORT newCount);

/* 6. Smash a record's FILE magic (in place, fixups untouched). */
int inj_smash_magic(const MKNTFS_IO *io, ULONG recno);

/* 7. Cross-link: rewrite victim's unnamed $DATA first run to claim the
 *    owner's first data cluster(s). */
int inj_crosslink(const MKNTFS_IO *io, ULONG ownerRec, ULONG victimRec);

/* 8. Overwrite the ParentDirectory of a record's first $FILE_NAME. */
int inj_break_fn_parent(const MKNTFS_IO *io, ULONG recno, ULONGLONG bogusRef);

/* 9. Flip one bit in $MFT:$BITMAP (fabricates an MFT-bitmap mismatch): set=1
 *    marks a slot used, set=0 marks it free.  Returns 0 on success. */
int inj_flip_mft_bitmap_bit(const MKNTFS_IO *io, ULONG recno, int set);

/* Read one raw $LogFile page (fixups untouched) for the H8 clean-stamp test.
 * Returns the log page size, or negative on failure. */
long inj_read_logfile_page(const MKNTFS_IO *io, ULONG pageIdx,
                           UCHAR *buf, ULONG bufLen);

#endif /* CHK_INJECT_H */
