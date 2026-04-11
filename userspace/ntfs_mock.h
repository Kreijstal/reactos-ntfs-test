/*
 * Mock NT kernel types and APIs for userspace NTFS driver testing.
 * This header is injected via -include before ntfs.h, preventing
 * <ntifs.h> and other kernel headers from loading.
 */
#ifndef _NTFS_MOCK_H_
#define _NTFS_MOCK_H_

/* Block real kernel headers */
#define _NTIFS_
/* Block the original ntfs.h (guard macro), so driver .c files get our patched stubs/ntfs.h */
#define NTFS_H
#define _NTDDK_
#define _NTDDDISK_H_
#define _NTINTSAFE_H_INCLUDED_
#define _PSEH2_H_
#define __SECTION_ATTRIBS_H
#define _INC_POPPACK
#define _INC_PSHPACK1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
/* Don't include <wchar.h> - WCHAR is uint16_t (Windows), not wchar_t (32-bit on Linux) */

/* Basic NT types */
typedef uint8_t   UCHAR, *PUCHAR, BYTE, *PBYTE, BOOLEAN, *PBOOLEAN;
typedef int8_t    CHAR, CCHAR, *PCHAR;
typedef uint16_t  USHORT, *PUSHORT, WCHAR, *PWCHAR;
typedef int16_t   SHORT;
typedef uint32_t  ULONG, *PULONG, DWORD;
typedef int32_t   LONG, *PLONG, NTSTATUS;
typedef uint64_t  ULONGLONG, *PULONGLONG;
typedef int64_t   LONGLONG, *PLONGLONG;
typedef void      *PVOID, *HANDLE, *PHANDLE;
typedef size_t    SIZE_T;
typedef const WCHAR *PCWSTR, *LPCWSTR;
typedef WCHAR *LPWSTR, *PWSTR;

/* UTF-16 string length (can't use wcslen - wchar_t is 32-bit on Linux) */
static inline size_t _ntfs_wcslen(const WCHAR *s)
{
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

typedef ULONG PFN_NUMBER;
typedef void  VOID;
typedef uintptr_t ULONG_PTR;
typedef intptr_t  LONG_PTR;

#define TRUE  1
#define FALSE 0
#ifndef NULL
#define NULL  ((void*)0)
#endif

#define IN
#define OUT
#define OPTIONAL
#define NTAPI
#define FASTCALL
#define FORCEINLINE static inline

/* Status codes */
#define STATUS_SUCCESS              ((NTSTATUS)0x00000000)
#define STATUS_END_OF_FILE          ((NTSTATUS)0xC0000011)
#define STATUS_NO_MEMORY            ((NTSTATUS)0xC0000017)
#define STATUS_BUFFER_OVERFLOW      ((NTSTATUS)0x80000005)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034)
#define STATUS_NOT_IMPLEMENTED      ((NTSTATUS)0xC0000002)
#define STATUS_NOT_SUPPORTED        ((NTSTATUS)0xC00000BB)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#define STATUS_UNSUCCESSFUL         ((NTSTATUS)0xC0000001)
#define STATUS_INVALID_PARAMETER    ((NTSTATUS)0xC000000D)
#define STATUS_NOT_FOUND            ((NTSTATUS)0xC0000225)
#define STATUS_BUFFER_TOO_SMALL     ((NTSTATUS)0xC0000023)
#define STATUS_CANT_WAIT            ((NTSTATUS)0xC00000D8)
#define STATUS_DISK_CORRUPT_ERROR     ((NTSTATUS)0xC0000032)
#define STATUS_DISK_FULL              ((NTSTATUS)0xC000007F)
#define STATUS_FILE_CORRUPT_ERROR    ((NTSTATUS)0xC0000102)
#define STATUS_OBJECT_NAME_INVALID   ((NTSTATUS)0xC0000033)
#define STATUS_OBJECT_PATH_NOT_FOUND ((NTSTATUS)0xC000003A)
#define STATUS_PARTIAL_COPY          ((NTSTATUS)0x8000000D)
#define STATUS_ACCESS_DENIED         ((NTSTATUS)0xC0000022)
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)0xC00000A2)
#define STATUS_DATA_ERROR            ((NTSTATUS)0xC000003E)
#define STATUS_USER_MAPPED_FILE      ((NTSTATUS)0xC0000243)
#define STATUS_FILE_IS_A_DIRECTORY   ((NTSTATUS)0xC00000BA)
#define STATUS_OBJECT_NAME_COLLISION ((NTSTATUS)0xC0000035)

#define NT_SUCCESS(Status)  (((NTSTATUS)(Status)) >= 0)

/* Large integer */
typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; };
    struct { ULONG LowPart; LONG HighPart; } u;
    LONGLONG QuadPart;
} LARGE_INTEGER, *PLARGE_INTEGER;

typedef union _ULARGE_INTEGER {
    struct { ULONG LowPart; ULONG HighPart; };
    struct { ULONG LowPart; ULONG HighPart; } u;
    ULONGLONG QuadPart;
} ULARGE_INTEGER, *PULARGE_INTEGER;

/* Unicode string */
typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWCHAR Buffer;
} UNICODE_STRING, *PUNICODE_STRING;
typedef const UNICODE_STRING *PCUNICODE_STRING;

/* List entry */
typedef struct _LIST_ENTRY {
    struct _LIST_ENTRY *Flink;
    struct _LIST_ENTRY *Blink;
} LIST_ENTRY, *PLIST_ENTRY;

#define InitializeListHead(ListHead) \
    ((ListHead)->Flink = (ListHead)->Blink = (ListHead))
#define IsListEmpty(ListHead) \
    ((ListHead)->Flink == (ListHead))
#define InsertTailList(ListHead, Entry) { \
    PLIST_ENTRY _Blink = (ListHead)->Blink; \
    (Entry)->Flink = (ListHead); \
    (Entry)->Blink = _Blink; \
    _Blink->Flink = (Entry); \
    (ListHead)->Blink = (Entry); \
}
#define RemoveEntryList(Entry) { \
    PLIST_ENTRY _Flink = (Entry)->Flink; \
    PLIST_ENTRY _Blink = (Entry)->Blink; \
    _Blink->Flink = _Flink; \
    _Flink->Blink = _Blink; \
}

/* Spin lock (no-op in userspace) */
typedef ULONG KSPIN_LOCK, *PKSPIN_LOCK;
typedef UCHAR KIRQL, *PKIRQL;
#define KeInitializeSpinLock(Lock) (*(Lock) = 0)
#define KeAcquireSpinLock(Lock, OldIrql) (*(OldIrql) = 0)
#define KeReleaseSpinLock(Lock, OldIrql)
#define PASSIVE_LEVEL 0
#define APC_LEVEL     1
#define DISPATCH_LEVEL 2
#define KeGetCurrentIrql() PASSIVE_LEVEL

/* Resource (no-op in userspace) */
typedef struct _ERESOURCE { int dummy; } ERESOURCE, *PERESOURCE;
#define ExInitializeResourceLite(R) (memset((R), 0, sizeof(*(R))), STATUS_SUCCESS)
#define ExDeleteResourceLite(R)
#define ExAcquireResourceExclusiveLite(R, W) (TRUE)
#define ExAcquireResourceSharedLite(R, W) (TRUE)
#define ExReleaseResourceLite(R)

/* Lookaside list */
typedef struct _NPAGED_LOOKASIDE_LIST {
    SIZE_T Size;
} NPAGED_LOOKASIDE_LIST, *PNPAGED_LOOKASIDE_LIST;

static inline void ExInitializeNPagedLookasideList(
    PNPAGED_LOOKASIDE_LIST L, void *Alloc, void *Free,
    ULONG Flags, SIZE_T Size, ULONG Tag, USHORT Depth)
{
    L->Size = Size;
}
#define ExDeleteNPagedLookasideList(L)

static inline PVOID ExAllocateFromNPagedLookasideList(PNPAGED_LOOKASIDE_LIST L)
{
    return calloc(1, L->Size);
}
static inline void ExFreeToNPagedLookasideList(PNPAGED_LOOKASIDE_LIST L, PVOID P)
{
    free(P);
}

/* Memory allocation */
#define NonPagedPool 0
#define PagedPool 1

static inline PVOID ExAllocatePoolWithTag(int PoolType, SIZE_T Size, ULONG Tag)
{
    return calloc(1, Size);
}
#define ExAllocatePool(PoolType, Size) calloc(1, Size)
#define ExFreePoolWithTag(P, Tag) free(P)
#define ExFreePool(P) free(P)

/* Memory operations */
#define RtlCopyMemory(Dst, Src, Len) memcpy(Dst, Src, Len)
#define RtlMoveMemory(Dst, Src, Len) memmove(Dst, Src, Len)
#define RtlZeroMemory(Dst, Len)      memset(Dst, 0, Len)
#define RtlCompareMemory(S1, S2, Len) _mock_RtlCompareMemory(S1, S2, Len)

static inline SIZE_T _mock_RtlCompareMemory(const void *s1, const void *s2, SIZE_T len)
{
    const UCHAR *p1 = (const UCHAR*)s1, *p2 = (const UCHAR*)s2;
    SIZE_T i;
    for (i = 0; i < len; i++)
        if (p1[i] != p2[i]) break;
    return i;
}

/* String operations */
static inline void RtlInitUnicodeString(PUNICODE_STRING Dst, PCWSTR Src)
{
    if (Src) {
        Dst->Length = (USHORT)(_ntfs_wcslen(Src) * sizeof(WCHAR));
        Dst->MaximumLength = Dst->Length + sizeof(WCHAR);
        Dst->Buffer = (PWCHAR)Src;
    } else {
        Dst->Length = Dst->MaximumLength = 0;
        Dst->Buffer = NULL;
    }
}

static inline void RtlFreeUnicodeString(PUNICODE_STRING S)
{
    if (S->Buffer) { free(S->Buffer); S->Buffer = NULL; }
    S->Length = S->MaximumLength = 0;
}

static inline LONG RtlCompareUnicodeString(PCUNICODE_STRING S1, PCUNICODE_STRING S2, BOOLEAN CaseInsensitive)
{
    USHORT len = S1->Length < S2->Length ? S1->Length : S2->Length;
    USHORT i;
    for (i = 0; i < len / sizeof(WCHAR); i++) {
        WCHAR c1 = S1->Buffer[i], c2 = S2->Buffer[i];
        if (CaseInsensitive) {
            if (c1 >= 'a' && c1 <= 'z') c1 -= 32;
            if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
        }
        if (c1 != c2) return c1 - c2;
    }
    return S1->Length - S2->Length;
}

static inline NTSTATUS RtlUpcaseUnicodeString(PUNICODE_STRING Dst, PCUNICODE_STRING Src, BOOLEAN Alloc)
{
    USHORT i;
    if (Alloc) {
        Dst->Buffer = (PWCHAR)malloc(Src->Length);
        if (!Dst->Buffer) return STATUS_NO_MEMORY;
        Dst->MaximumLength = Src->Length;
    }
    Dst->Length = Src->Length;
    for (i = 0; i < Src->Length / sizeof(WCHAR); i++) {
        WCHAR c = Src->Buffer[i];
        Dst->Buffer[i] = (c >= 'a' && c <= 'z') ? c - 32 : c;
    }
    return STATUS_SUCCESS;
}

static inline BOOLEAN RtlIsNameLegalDOS8Dot3(PCUNICODE_STRING Name, void *OemName, PBOOLEAN Spaces)
{
    if (Spaces) *Spaces = FALSE;
    return TRUE;
}

static inline BOOLEAN RtlEqualUnicodeString(PCUNICODE_STRING S1, PCUNICODE_STRING S2, BOOLEAN CaseInsensitive)
{
    if (S1->Length != S2->Length) return FALSE;
    return RtlCompareUnicodeString(S1, S2, CaseInsensitive) == 0;
}

/* Bitmap */
typedef struct _RTL_BITMAP {
    ULONG SizeOfBitMap;
    PULONG Buffer;
} RTL_BITMAP, *PRTL_BITMAP;

#define RtlInitializeBitMap(B, Buf, Size) do { (B)->Buffer = (Buf); (B)->SizeOfBitMap = (Size); } while(0)
#define RtlInitializeBitmap RtlInitializeBitMap
#define RtlCheckBit(B, Bit) (((B)->Buffer[(Bit)/32] >> ((Bit)%32)) & 1)
#define RtlSetBits(B, Start, Count) do { ULONG _i; for(_i=(Start);_i<(Start)+(Count);_i++) (B)->Buffer[_i/32]|=(1u<<(_i%32)); } while(0)
#define RtlClearBits(B, Start, Count) do { ULONG _i; for(_i=(Start);_i<(Start)+(Count);_i++) (B)->Buffer[_i/32]&=~(1u<<(_i%32)); } while(0)

static inline ULONG RtlFindClearBitsAndSet(PRTL_BITMAP B, ULONG Count, ULONG Hint)
{
    /* Simplified - find first run of Count clear bits */
    ULONG i, run = 0, start = Hint;
    for (i = Hint; i < B->SizeOfBitMap; i++) {
        if (!RtlCheckBit(B, i)) {
            if (run == 0) start = i;
            if (++run >= Count) {
                RtlSetBits(B, start, Count);
                return start;
            }
        } else {
            run = 0;
        }
    }
    return (ULONG)-1;
}

/* FsRtl Large MCB (simplified stub) */
typedef struct _LARGE_MCB {
    ULONG Count;
    struct { LONGLONG Vbn; LONGLONG Lbn; LONGLONG Count; } Entries[1024];
} LARGE_MCB, *PLARGE_MCB;

static inline void FsRtlInitializeLargeMcb(PLARGE_MCB Mcb, int PoolType)
{
    memset(Mcb, 0, sizeof(*Mcb));
}
#define FsRtlUninitializeLargeMcb(M)
#define FsRtlTruncateLargeMcb(M, V)

static inline BOOLEAN FsRtlAddLargeMcbEntry(PLARGE_MCB M, LONGLONG Vbn, LONGLONG Lbn, LONGLONG Count)
{
    /* The kernel's FsRtlAddLargeMcbEntry keeps entries sorted by Vbn and
     * coalesces adjacent runs. The earlier mock just appended every entry,
     * which caused two separate bugs:
     *   - bloat: 159 separate 1-cluster runs instead of one merged run,
     *     overflowing attribute slots in test_btree_split.
     *   - out-of-order entries: a hole-fill that splices a low-Vbn entry
     *     into the middle of an existing MCB would land at the END,
     *     re-introducing a sparse "gap" on re-encode and causing
     *     WriteAttribute to loop forever.
     * Reproduce the kernel: insert sorted by Vbn, coalesce on either side. */
    ULONG ins, i;

    /* Find the insertion position (first entry with Vbn > new Vbn). */
    for (ins = 0; ins < M->Count; ins++) {
        if (M->Entries[ins].Vbn > Vbn)
            break;
    }

    /* Coalesce with the previous entry if it abuts the new one. */
    if (ins > 0) {
        ULONG p = ins - 1;
        if (M->Entries[p].Vbn + M->Entries[p].Count == Vbn &&
            M->Entries[p].Lbn != -1 && Lbn != -1 &&
            M->Entries[p].Lbn + M->Entries[p].Count == Lbn)
        {
            M->Entries[p].Count += Count;
            /* And see if we can also absorb the next entry. */
            if (ins < M->Count &&
                M->Entries[p].Vbn + M->Entries[p].Count == M->Entries[ins].Vbn &&
                M->Entries[ins].Lbn != -1 &&
                M->Entries[p].Lbn + M->Entries[p].Count == M->Entries[ins].Lbn)
            {
                M->Entries[p].Count += M->Entries[ins].Count;
                for (i = ins; i + 1 < M->Count; i++)
                    M->Entries[i] = M->Entries[i + 1];
                M->Count--;
            }
            return TRUE;
        }
    }

    /* Coalesce with the next entry if the new one abuts it. */
    if (ins < M->Count) {
        if (Vbn + Count == M->Entries[ins].Vbn &&
            Lbn != -1 && M->Entries[ins].Lbn != -1 &&
            Lbn + Count == M->Entries[ins].Lbn)
        {
            M->Entries[ins].Vbn = Vbn;
            M->Entries[ins].Lbn = Lbn;
            M->Entries[ins].Count += Count;
            return TRUE;
        }
    }

    if (M->Count >= 1024)
        return TRUE;

    /* Make room and insert at position 'ins'. */
    for (i = M->Count; i > ins; i--)
        M->Entries[i] = M->Entries[i - 1];
    M->Entries[ins].Vbn = Vbn;
    M->Entries[ins].Lbn = Lbn;
    M->Entries[ins].Count = Count;
    M->Count++;
    return TRUE;
}

static inline BOOLEAN FsRtlLookupLargeMcbEntry(PLARGE_MCB M, LONGLONG Vbn,
    PLONGLONG Lbn, PLONGLONG CountFromLbn, PLONGLONG StartingLbn,
    PLONGLONG CountFromStartingLbn, PULONG Index)
{
    ULONG i;
    for (i = 0; i < M->Count; i++) {
        if (Vbn >= M->Entries[i].Vbn && Vbn < M->Entries[i].Vbn + M->Entries[i].Count) {
            LONGLONG off = Vbn - M->Entries[i].Vbn;
            if (Lbn) *Lbn = M->Entries[i].Lbn + off;
            if (CountFromLbn) *CountFromLbn = M->Entries[i].Count - off;
            if (StartingLbn) *StartingLbn = M->Entries[i].Lbn;
            if (CountFromStartingLbn) *CountFromStartingLbn = M->Entries[i].Count;
            if (Index) *Index = i;
            return TRUE;
        }
    }
    return FALSE;
}

static inline BOOLEAN FsRtlLookupLastLargeMcbEntry(PLARGE_MCB M, PLONGLONG Vbn, PLONGLONG Lbn)
{
    if (M->Count == 0) return FALSE;
    ULONG i = M->Count - 1;
    *Vbn = M->Entries[i].Vbn + M->Entries[i].Count - 1;
    *Lbn = M->Entries[i].Lbn + M->Entries[i].Count - 1;
    return TRUE;
}

static inline BOOLEAN FsRtlGetNextLargeMcbEntry(PLARGE_MCB M, ULONG Index,
    PLONGLONG Vbn, PLONGLONG Lbn, PLONGLONG Count)
{
    if (Index >= M->Count) return FALSE;
    *Vbn = M->Entries[Index].Vbn;
    *Lbn = M->Entries[Index].Lbn;
    *Count = M->Entries[Index].Count;
    return TRUE;
}

/* FsRtl name matching */
static inline BOOLEAN FsRtlIsNameInExpression(PUNICODE_STRING Expr, PUNICODE_STRING Name,
    BOOLEAN IgnoreCase, PWCHAR UpcaseTable)
{
    /* Simplified: just compare directly */
    return RtlCompareUnicodeString(Expr, Name, IgnoreCase) == 0;
}

static inline BOOLEAN FsRtlDoesNameContainWildCards(PUNICODE_STRING Name)
{
    USHORT i;
    for (i = 0; i < Name->Length / sizeof(WCHAR); i++) {
        WCHAR c = Name->Buffer[i];
        if (c == '*' || c == '?' || c == '"' || c == '<' || c == '>')
            return TRUE;
    }
    return FALSE;
}

static inline void FsRtlDissectName(UNICODE_STRING Path, PUNICODE_STRING First, PUNICODE_STRING Remaining)
{
    USHORT i;
    /* Skip leading backslash */
    USHORT start = 0;
    if (Path.Length >= sizeof(WCHAR) && Path.Buffer[0] == '\\') start = 1;

    for (i = start; i < Path.Length / sizeof(WCHAR); i++) {
        if (Path.Buffer[i] == '\\') {
            First->Buffer = Path.Buffer + start;
            First->Length = (i - start) * sizeof(WCHAR);
            First->MaximumLength = First->Length;
            Remaining->Buffer = Path.Buffer + i + 1;
            Remaining->Length = Path.Length - (i + 1) * sizeof(WCHAR);
            Remaining->MaximumLength = Remaining->Length;
            return;
        }
    }
    First->Buffer = Path.Buffer + start;
    First->Length = Path.Length - start * sizeof(WCHAR);
    First->MaximumLength = First->Length;
    Remaining->Buffer = NULL;
    Remaining->Length = Remaining->MaximumLength = 0;
}

/* Cache manager stubs */
typedef struct _CC_FILE_SIZES { LARGE_INTEGER a, b, c; } CC_FILE_SIZES, *PCC_FILE_SIZES;
typedef struct _CACHE_MANAGER_CALLBACKS { void *a, *b, *c, *d; } CACHE_MANAGER_CALLBACKS;
#define CcInitializeCacheMap(F, S, P, C, ...) ((void)0)
#define CcUninitializeCacheMap(F, T, E) ((BOOLEAN)TRUE)
#define CcSetFileSizes(F, S)
/* CcFlushCache, CcPurgeCacheSection defined below after PSECTION_OBJECT_POINTERS */

#define STATUS_PENDING ((NTSTATUS)0x00000103)

/* IRP / IO types */
typedef struct _IO_STACK_LOCATION { int dummy; } IO_STACK_LOCATION, *PIO_STACK_LOCATION;
typedef struct _WORK_QUEUE_ITEM { LIST_ENTRY List; void *WorkerRoutine; PVOID Parameter; } WORK_QUEUE_ITEM;
typedef struct _FSRTL_COMMON_FCB_HEADER {
    SHORT NodeTypeCode; SHORT NodeByteSize;
    UCHAR Flags; UCHAR IsFastIoPossible; UCHAR Flags2; UCHAR Reserved;
    PERESOURCE Resource; PERESOURCE PagingIoResource;
    LARGE_INTEGER AllocationSize; LARGE_INTEGER FileSize; LARGE_INTEGER ValidDataLength;
} FSRTL_COMMON_FCB_HEADER;
typedef int LOCK_OPERATION;

/* Device/File/IRP stubs (opaque pointers in parsing code) */
typedef struct _SECTION_OBJECT_POINTERS { PVOID DataSectionObject, SharedCacheMap, ImageSectionObject; } SECTION_OBJECT_POINTERS, *PSECTION_OBJECT_POINTERS;
typedef struct _DEVICE_OBJECT { int dummy; } DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct _DRIVER_OBJECT { int dummy; } DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct _FILE_OBJECT {
    PVOID FsContext; PVOID FsContext2;
    UNICODE_STRING FileName;
    LARGE_INTEGER CurrentByteOffset;
    ULONG Flags;
    SECTION_OBJECT_POINTERS SectionObjectPointer_storage;
    PSECTION_OBJECT_POINTERS SectionObjectPointer;
} FILE_OBJECT, *PFILE_OBJECT;
typedef struct _VPB { int dummy; } VPB, *PVPB;
typedef struct _IRP { int dummy; } IRP, *PIRP;
/* DRIVER_DISPATCH/DRIVER_INITIALIZE: DDK forward declaration annotations.
 * Handled by sed-patching ntfs.h (see Makefile stubs/ntfs.h target). */

/* Additional types needed by driver .c files */
#define ALIGN_UP_BY(size, align) (((ULONG_PTR)(size) + (align) - 1) & ~((ULONG_PTR)(align) - 1))
/* VALUE_OFFSET_ALIGNMENT is defined by ntfs.h (=4) — don't redefine here */
#define KeQuerySystemTime(T) ((T)->QuadPart = 0)
#define ObDereferenceObject(O)
#define IoSetShareAccess(a,b,c,d)
#define IoUpdateShareAccess(f, s)
typedef struct _SHARE_ACCESS { int dummy; } SHARE_ACCESS, *PSHARE_ACCESS;

static inline PFILE_OBJECT IoCreateStreamFileObject(PFILE_OBJECT Related, PDEVICE_OBJECT DevObj)
{
    PFILE_OBJECT fo = (PFILE_OBJECT)calloc(1, sizeof(FILE_OBJECT));
    return fo;
}
typedef BOOLEAN (*_FAST_IO_CHECK_IF_POSSIBLE_FN)(void);
typedef BOOLEAN (*_FAST_IO_READ_FN)(void);
typedef BOOLEAN (*_FAST_IO_WRITE_FN)(void);
/* ntfs.h uses "FAST_IO_READ NtfsFastIoRead;" as forward decl (like DRIVER_DISPATCH) */
#define FAST_IO_CHECK_IF_POSSIBLE BOOLEAN
#define FAST_IO_READ BOOLEAN
#define FAST_IO_WRITE BOOLEAN
typedef struct _FAST_IO_DISPATCH { ULONG SizeOfFastIoDispatch; _FAST_IO_CHECK_IF_POSSIBLE_FN a; _FAST_IO_READ_FN b; _FAST_IO_WRITE_FN c; } FAST_IO_DISPATCH;
typedef struct _IO_STATUS_BLOCK { NTSTATUS Status; ULONG_PTR Information; } IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef ULONGLONG ULONG64;
typedef LONGLONG LONG64;

#include <limits.h>
#ifndef ULONG_MAX
#define ULONG_MAX 0xFFFFFFFFUL
#endif
#define MAXULONG ULONG_MAX

#define ALIGN_UP(size, type) ALIGN_UP_BY(size, sizeof(type))
#define NT_ASSERT ASSERT
#define NT_VERIFY(x) ASSERT(x)
#define DbgPrint(...) fprintf(stderr, __VA_ARGS__)
#define UNICODE_NULL ((WCHAR)0)

/* wcscmp for uint16_t WCHAR */
static inline int _mock_wcscmp(const WCHAR *s1, const WCHAR *s2)
{
    while (*s1 && *s1 == *s2) { s1++; s2++; }
    return *s1 - *s2;
}
#define wcscmp _mock_wcscmp
#define wcslen _ntfs_wcslen
#define wcsrchr(s,c) _mock_wcsrchr(s,c)
#define _wcsicmp(s1,s2) _mock_wcsicmp(s1,s2)
static inline int _mock_wcsicmp(const WCHAR *s1, const WCHAR *s2)
{
    while (*s1 && *s2) {
        WCHAR c1 = *s1, c2 = *s2;
        if (c1 >= 'a' && c1 <= 'z') c1 -= 32;
        if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
        if (c1 != c2) return c1 - c2;
        s1++; s2++;
    }
    return *s1 - *s2;
}
static inline WCHAR *_mock_wcsrchr(const WCHAR *s, WCHAR c)
{
    const WCHAR *last = NULL;
    while (*s) { if (*s == c) last = s; s++; }
    return (WCHAR*)last;
}

/* Debug output */
#define DPRINT(fmt, ...)  /* silent */
#define DPRINT1(fmt, ...) fprintf(stderr, fmt, ##__VA_ARGS__)
#define ASSERT(x)         do { if (!(x)) { fprintf(stderr, "ASSERT FAILED: %s at %s:%d\n", #x, __FILE__, __LINE__); abort(); } } while(0)

/* ExRaiseStatus - in userspace, just longjmp or abort */
#define ExRaiseStatus(S) do { fprintf(stderr, "ExRaiseStatus(%lx)\n", (unsigned long)(S)); abort(); } while(0)

/* PSEH - no-op for userspace */
#define _SEH2_TRY
#define _SEH2_EXCEPT(x) if(0)
#define _SEH2_END
#define _SEH2_YIELD(x) x
#define _SEH2_GetExceptionCode() STATUS_SUCCESS

/* Misc macros */
#define CONTAINING_RECORD(Ptr, Type, Field) \
    ((Type *)((char *)(Ptr) - offsetof(Type, Field)))
#ifndef FIELD_OFFSET
#define FIELD_OFFSET(Type, Field) offsetof(Type, Field)
#endif
#define BooleanFlagOn(F, SF) ((BOOLEAN)(((F) & (SF)) != 0))
#define FlagOn(F, SF) ((F) & (SF))
#define SetFlag(F, SF) ((F) |= (SF))
#define ClearFlag(F, SF) ((F) &= ~(SF))
#ifndef min
#define min(a,b) ((a)<(b)?(a):(b))
#endif
#ifndef max
#define max(a,b) ((a)>(b)?(a):(b))
#endif

#define MAXIMUM_VOLUME_LABEL_LENGTH 32
#define PAGE_SIZE 4096

/* CODE_SEG - no-op */
#define CODE_SEG(x)

/* Pack pragmas — redirect to GCC packed attribute via stub headers */
/* Create stub pshpack1.h and poppack.h if they don't exist */

/* Disk I/O - to be provided by test harness */
NTSTATUS NtfsReadDisk(PDEVICE_OBJECT DeviceObject,
                      LONGLONG StartingOffset,
                      ULONG Length,
                      ULONG SectorSize,
                      PUCHAR Buffer,
                      BOOLEAN Override);

/* MmCanFileBeTruncated stub */
static inline BOOLEAN MmCanFileBeTruncated(PSECTION_OBJECT_POINTERS S, PLARGE_INTEGER NewSize)
{
    return TRUE;
}

/* MmFlushForWrite stub — no cache to flush in userspace */
static inline BOOLEAN MmFlushForWrite(PSECTION_OBJECT_POINTERS S, PLARGE_INTEGER NewSize)
{
    return TRUE;
}

/* MmFlushImageSection / MmForceSectionClosed — no Mm subsystem in userspace */
static inline BOOLEAN MmFlushImageSection(PSECTION_OBJECT_POINTERS S, ULONG FlushType)
{
    return TRUE;
}
static inline BOOLEAN MmForceSectionClosed(PSECTION_OBJECT_POINTERS S, BOOLEAN DelaySegment)
{
    return TRUE;
}

/* Cache manager flush/purge stubs (declared after PSECTION_OBJECT_POINTERS exists) */
static inline void CcFlushCache(PSECTION_OBJECT_POINTERS S, PLARGE_INTEGER Off, ULONG Len, PIO_STATUS_BLOCK Iosb)
{
    if (Iosb) { Iosb->Status = STATUS_SUCCESS; Iosb->Information = 0; }
}
static inline BOOLEAN CcPurgeCacheSection(PSECTION_OBJECT_POINTERS S, PLARGE_INTEGER Off, ULONG Len, BOOLEAN U)
{
    return TRUE;
}

/* NTFS_CHECK_POOL in ntfs.h is a Windows-kernel-pool metadata sanity check
 * that walks the allocation header (P-16) as if it were a Windows pool header.
 * In userspace under glibc malloc, the bytes there are completely different
 * metadata, so the check reads garbage and triggers spurious "corruption"
 * asserts (or out-of-bounds reads under ASan).  Disable DBG so the ntfs.h
 * macro definition picks the no-op branch. */
#ifdef DBG
#undef DBG
#endif

/* Now include the patched ntfs.h (with DRIVER_DISPATCH lines removed) */
#undef NTFS_H
#include <ntfs.h>

#endif /* _NTFS_MOCK_H_ */
