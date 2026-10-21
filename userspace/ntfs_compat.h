/*
 * Call-signature compatibility between NTFS driver generations, for TEST
 * translation units only (the gate force-includes it into test sources,
 * never into driver sources).
 *
 * A test written against one driver's prototype keeps building against the
 * other ONLY where the two calls mean the same thing:
 *
 *   NtfsFindMftRecord / NtfsFindFileAt   8 args (OutFoundName) <-> 7 args.
 *       Dropping the output is equivalent only when the caller passes NULL;
 *       anything else aborts with a harness message.
 *   GetBestFileNameFromRecord            3 args (SpillBuffer) <-> 2 args.
 *       Same rule: only a NULL SpillBuffer may be dropped.
 *   AddStandardInformation               3 args (FileAttributes) <-> 2 args.
 *       The 2-argument form always writes ARCHIVE; the 3-argument form writes
 *       ARCHIVE | FileAttributes.  Dropping is equivalent only for 0/ARCHIVE;
 *       anything else aborts with a harness message.
 *   CompareTreeKeys                      4 args (CollationRule) <-> 3 args.
 *       The 3-argument form is $FILE_NAME collation; any other rule aborts.
 *   DecodeRun                            3 args -> 4 args (IsSparse).
 *       The 3-argument contract reports a sparse run as offset -1; that is
 *       rebuilt from IsSparse.
 *   NtfsIsDirectoryEmpty                 4 args (CaseSensitive) <-> 3 args.
 *       Emptiness does not depend on case.
 *
 * Signatures whose meaning differs (NtfsDeleteFileRecord by FCB+link name vs
 * by MFT index, NtfsRemoveFilenameFromDirectory by name vs by FILENAME
 * attribute) are deliberately NOT adapted: such a test is reported as not
 * buildable until the driver grows the API.
 *
 * Which shape the driver has comes from ntfs_features.h (probe_features.sh).
 */
#ifndef NTFS_COMPAT_H
#define NTFS_COMPAT_H

#include "ntfs_features.h"

#define _NC_NARGS(...) _NC_NARGS_(__VA_ARGS__, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)
#define _NC_NARGS_(_1, _2, _3, _4, _5, _6, _7, _8, _9, _10, N, ...) N
#define _NC_CAT(a, b) _NC_CAT_(a, b)
#define _NC_CAT_(a, b) a##b
#define _NC_DISPATCH(base, ...) _NC_CAT(base, _NC_NARGS(__VA_ARGS__))(__VA_ARGS__)

#define _NC_HARNESS_ABORT(msg) \
    do { fprintf(stderr, "ntfs_compat: %s (%s:%d)\n", msg, __FILE__, __LINE__); abort(); } while (0)

/*
 * NtfsFindMftRecord / NtfsFindFileAt / GetBestFileNameFromRecord take an
 * optional trailing pointer.  Callers pass compound literals whose braces
 * hide commas from the preprocessor, so the arity is found at run time
 * instead: the macro appends a sentinel and a variadic wrapper reads at most
 * one extra argument.  The fixed parameters keep full type checking.
 */
#include <stdarg.h>
#define _NC_END ((void *)&_nc_end_marker)
static const char _nc_end_marker;

/* Reads the optional trailing pointer; *Present tells whether one was passed. */
#define _NC_TAKE_OPT(ap, out, present) \
    do { void *_v = va_arg(ap, void *); \
         if (_v == _NC_END) { (present) = 0; (out) = NULL; } \
         else { (present) = 1; (out) = _v; } } while (0)

static inline NTSTATUS
_NcFindMftRecordV(PDEVICE_EXTENSION Vcb, ULONGLONG MFTIndex, PUNICODE_STRING FileName,
                  PULONG FirstEntry, BOOLEAN DirSearch, BOOLEAN CaseSensitive,
                  ULONGLONG *OutMFTIndex, ...)
{
    va_list ap; void *Opt; int Present;
    va_start(ap, OutMFTIndex); _NC_TAKE_OPT(ap, Opt, Present); va_end(ap);
#ifdef NTFS_SIG_FINDMFTRECORD_8
    (void)Present;
    return (NtfsFindMftRecord)(Vcb, MFTIndex, FileName, FirstEntry, DirSearch,
                               CaseSensitive, OutMFTIndex, (PFILENAME_ATTRIBUTE)Opt);
#else
    if (Present && Opt != NULL)
        _NC_HARNESS_ABORT("NtfsFindMftRecord: OutFoundName must be NULL: this driver has no such output");
    return (NtfsFindMftRecord)(Vcb, MFTIndex, FileName, FirstEntry, DirSearch,
                               CaseSensitive, OutMFTIndex);
#endif
}
#define NtfsFindMftRecord(...) _NcFindMftRecordV(__VA_ARGS__, _NC_END)

static inline NTSTATUS
_NcFindFileAtV(PDEVICE_EXTENSION Vcb, PUNICODE_STRING SearchPattern, PULONG FirstEntry,
               PFILE_RECORD_HEADER *FileRecord, PULONGLONG MFTIndex,
               ULONGLONG CurrentMFTIndex, BOOLEAN CaseSensitive, ...)
{
    va_list ap; void *Opt; int Present;
    va_start(ap, CaseSensitive); _NC_TAKE_OPT(ap, Opt, Present); va_end(ap);
#ifdef NTFS_SIG_FINDFILEAT_8
    (void)Present;
    return (NtfsFindFileAt)(Vcb, SearchPattern, FirstEntry, FileRecord, MFTIndex,
                            CurrentMFTIndex, CaseSensitive, (PFILENAME_ATTRIBUTE)Opt);
#else
    if (Present && Opt != NULL)
        _NC_HARNESS_ABORT("NtfsFindFileAt: OutFoundName must be NULL: this driver has no such output");
    return (NtfsFindFileAt)(Vcb, SearchPattern, FirstEntry, FileRecord, MFTIndex,
                            CurrentMFTIndex, CaseSensitive);
#endif
}
#define NtfsFindFileAt(...) _NcFindFileAtV(__VA_ARGS__, _NC_END)

static inline PFILENAME_ATTRIBUTE
_NcGetBestFileNameV(PDEVICE_EXTENSION Vcb, PFILE_RECORD_HEADER FileRecord, ...)
{
    va_list ap; void *Opt; int Present;
    va_start(ap, FileRecord); _NC_TAKE_OPT(ap, Opt, Present); va_end(ap);
#ifdef NTFS_SIG_GETBESTFILENAME_3
    (void)Present;
    return (GetBestFileNameFromRecord)(Vcb, FileRecord, (PFILENAME_ATTRIBUTE)Opt);
#else
    if (Present && Opt != NULL)
        _NC_HARNESS_ABORT("GetBestFileNameFromRecord: SpillBuffer must be NULL: this driver has no such output");
    return (GetBestFileNameFromRecord)(Vcb, FileRecord);
#endif
}
#define GetBestFileNameFromRecord(...) _NcGetBestFileNameV(__VA_ARGS__, _NC_END)

/* ---- AddStandardInformation ---- */
#define AddStandardInformation(...) _NC_DISPATCH(_NcAddStdInfo, __VA_ARGS__)
#ifdef NTFS_SIG_ADDSTDINFO_3
#define _NcAddStdInfo3(...) (AddStandardInformation)(__VA_ARGS__)
#define _NcAddStdInfo2(a, b) (AddStandardInformation)(a, b, 0)
#else
#define _NcAddStdInfo2(...) (AddStandardInformation)(__VA_ARGS__)
#define _NcAddStdInfo3(a, b, c) \
    ({ if (((ULONG)(c)) & ~(ULONG)NTFS_FILE_TYPE_ARCHIVE) \
           _NC_HARNESS_ABORT("AddStandardInformation: FileAttributes other than ARCHIVE " \
                             "cannot be expressed with this driver"); \
       (AddStandardInformation)(a, b); })
#endif

/* ---- CompareTreeKeys ---- */
#define CompareTreeKeys(...) _NC_DISPATCH(_NcCompareTreeKeys, __VA_ARGS__)
#ifdef NTFS_SIG_COMPARETREEKEYS_4
#define _NcCompareTreeKeys4(...) (CompareTreeKeys)(__VA_ARGS__)
#define _NcCompareTreeKeys3(a, b, c) (CompareTreeKeys)(a, b, COLLATION_FILE_NAME, c)
#else
#define _NcCompareTreeKeys3(...) (CompareTreeKeys)(__VA_ARGS__)
#define _NcCompareTreeKeys4(a, b, r, c) \
    ({ if ((ULONG)(r) != COLLATION_FILE_NAME) \
           _NC_HARNESS_ABORT("CompareTreeKeys: this driver only collates $FILE_NAME keys"); \
       (CompareTreeKeys)(a, b, c); })
#endif

/* ---- DecodeRun ---- */
#ifdef NTFS_SIG_DECODERUN_4
#define DecodeRun(...) _NC_DISPATCH(_NcDecodeRun, __VA_ARGS__)
#define _NcDecodeRun4(...) (DecodeRun)(__VA_ARGS__)
#define _NcDecodeRun3(a, b, c) \
    ({ BOOLEAN _nc_sparse; PUCHAR _nc_r = (DecodeRun)(a, b, c, &_nc_sparse); \
       if (_nc_sparse) *(b) = -1; _nc_r; })
#endif

/* ---- NtfsIsDirectoryEmpty ---- */
#define NtfsIsDirectoryEmpty(...) _NC_DISPATCH(_NcIsDirEmpty, __VA_ARGS__)
#ifdef NTFS_SIG_ISDIREMPTY_4
#define _NcIsDirEmpty4(...) (NtfsIsDirectoryEmpty)(__VA_ARGS__)
#define _NcIsDirEmpty3(a, b, c) (NtfsIsDirectoryEmpty)(a, b, FALSE, c)
#else
#define _NcIsDirEmpty3(...) (NtfsIsDirectoryEmpty)(__VA_ARGS__)
#define _NcIsDirEmpty4(a, b, cs, e) ((void)(cs), (NtfsIsDirectoryEmpty)(a, b, e))
#endif


/*
 * What NtfsMountVolume initializes in a VCB before it is used.  A test that
 * builds a DEVICE_EXTENSION by hand instead of mounting calls this right
 * after zeroing it (the kernel mock's ERESOURCEs check initialization).
 */
static inline VOID
NtfsTestInitVcbResources(PDEVICE_EXTENSION Vcb)
{
    ExInitializeResourceLite(&Vcb->MftAllocationResource);
    ExInitializeResourceLite(&Vcb->MftContextResource);
    ExInitializeResourceLite(&Vcb->IoResource);
    ExInitializeResourceLite(&Vcb->PagingResource);
    ExInitializeResourceLite(&Vcb->DirResource);
    ExInitializeResourceLite(&Vcb->IndexResource);
    ExInitializeResourceLite(&Vcb->BitmapResource);
    ExInitializeResourceLite(&Vcb->QuotaResource);
    ExInitializeResourceLite(&Vcb->UsnResource);
}

#endif /* NTFS_COMPAT_H */
