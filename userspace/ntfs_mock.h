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
#ifndef UNREFERENCED_PARAMETER
#define UNREFERENCED_PARAMETER(P) ((void)(P))
#endif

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
#define STATUS_LOG_FILE_FULL          ((NTSTATUS)0xC0000188)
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
#define STATUS_NOT_A_REPARSE_POINT   ((NTSTATUS)0xC0000275)
#define STATUS_IO_REPARSE_DATA_INVALID ((NTSTATUS)0xC0000278)
#define STATUS_IO_REPARSE_TAG_INVALID  ((NTSTATUS)0xC0000276)
#define STATUS_IO_REPARSE_TAG_MISMATCH ((NTSTATUS)0xC0000277)
#define STATUS_REPARSE_ATTRIBUTE_CONFLICT ((NTSTATUS)0xC00002B2)
#define STATUS_REPARSE               ((NTSTATUS)0x00000104)
#define STATUS_OBJECTID_NOT_FOUND    ((NTSTATUS)0xC00002F0)
#define STATUS_DUPLICATE_NAME        ((NTSTATUS)0xC00000BD)
#define STATUS_VOLUME_NOT_UPGRADED   ((NTSTATUS)0xC000029C)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010)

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
static inline PLIST_ENTRY RemoveHeadList(PLIST_ENTRY ListHead) { \
    PLIST_ENTRY _Entry = (ListHead)->Flink; \
    PLIST_ENTRY _Flink = _Entry->Flink; \
    (ListHead)->Flink = _Flink; \
    _Flink->Blink = (ListHead); \
    return _Entry; \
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

/* Interlocked ops (single-threaded harness: plain non-atomic emulation) */
static inline PVOID _MockInterlockedExchangePointer(PVOID volatile *Dst, PVOID Val)
{ PVOID Old = *Dst; *Dst = Val; return Old; }
#define InterlockedExchangePointer(Dst, Val) \
    _MockInterlockedExchangePointer((PVOID volatile *)(Dst), (PVOID)(Val))
static inline LONG _MockInterlockedExchange(LONG volatile *Dst, LONG Val)
{ LONG Old = *Dst; *Dst = Val; return Old; }
#define InterlockedExchange(Dst, Val) _MockInterlockedExchange((LONG volatile *)(Dst), (LONG)(Val))
static inline LONG _MockInterlockedIncrement(LONG volatile *V) { return ++(*V); }
static inline LONG _MockInterlockedDecrement(LONG volatile *V) { return --(*V); }
#define InterlockedIncrement(V) _MockInterlockedIncrement((LONG volatile *)(V))
#define InterlockedDecrement(V) _MockInterlockedDecrement((LONG volatile *)(V))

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

static inline void RtlInitEmptyUnicodeString(PUNICODE_STRING Dst, PWCHAR Buffer, USHORT MaximumLength)
{
    Dst->Buffer = Buffer;
    Dst->Length = 0;
    Dst->MaximumLength = MaximumLength;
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

/* ASCII folding, the same RtlUpcaseUnicodeString below does */
static inline WCHAR RtlUpcaseUnicodeChar(WCHAR c)
{
    return (c >= 'a' && c <= 'z') ? c - 32 : c;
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

/* Real(ish) 8.3 validity check: base of 1-8 chars, at most one dot, extension
 * of 0-3 chars, DOS-legal charset.  The always-TRUE stub hid the driver\'s
 * name-namespace policy (NTFS_FILE_NAME_WIN32_AND_DOS vs POSIX) from tests. */
static inline BOOLEAN RtlIsNameLegalDOS8Dot3(PCUNICODE_STRING Name, void *OemName, PBOOLEAN Spaces)
{
    ULONG n = Name->Length / sizeof(WCHAR);
    ULONG i, dot = (ULONG)-1;
    (void)OemName;
    if (Spaces) *Spaces = FALSE;
    if (n == 0 || n > 12) return FALSE;
    for (i = 0; i < n; i++) {
        WCHAR c = Name->Buffer[i];
        if (c == L'.') {
            if (dot != (ULONG)-1) return FALSE;   /* only one dot */
            dot = i;
            continue;
        }
        if (c == L' ') { if (Spaces) *Spaces = TRUE; return FALSE; }
        if (c < 0x20 || c > 0x7E) return FALSE;
        if (c == L'"' || c == L'*' || c == L'+' || c == L',' || c == L';' ||
            c == L'<' || c == L'=' || c == L'>' || c == L'?' || c == L'[' ||
            c == L']' || c == L'|' || c == L'\\' || c == L'/' || c == L':')
            return FALSE;
    }
    if (dot == (ULONG)-1)
        return n <= 8;
    if (dot == 0 || dot > 8) return FALSE;
    return (n - dot - 1) <= 3;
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
static inline void _FsRtlTruncateLargeMcb(PLARGE_MCB M, LONGLONG V)
{
    /* Remove all entries with Vbn >= V, and trim partial entries */
    ULONG i;
    for (i = 0; i < M->Count; i++) {
        if (M->Entries[i].Vbn >= V) {
            M->Count = i;
            return;
        }
        if (M->Entries[i].Vbn + M->Entries[i].Count > V) {
            M->Entries[i].Count = V - M->Entries[i].Vbn;
            M->Count = i + 1;
            return;
        }
    }
}
#define FsRtlTruncateLargeMcb(M, V) _FsRtlTruncateLargeMcb(M, V)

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

    if (M->Count >= 1024) {
        fprintf(stderr, "PANIC: FsRtlAddLargeMcbEntry: MCB overflow (%u entries), Vbn=%lld Lbn=%lld Count=%lld\n",
                M->Count, (long long)Vbn, (long long)Lbn, (long long)Count);
        abort();
    }

    /* Make room and insert at position 'ins'. */
    for (i = M->Count; i > ins; i--)
        M->Entries[i] = M->Entries[i - 1];
    M->Entries[ins].Vbn = Vbn;
    M->Entries[ins].Lbn = Lbn;
    M->Entries[ins].Count = Count;
    M->Count++;
    return TRUE;
}

static inline void FsRtlRemoveLargeMcbEntry(PLARGE_MCB M, LONGLONG Vbn, LONGLONG Count)
{
    /* Remove the range [Vbn, Vbn+Count) from the MCB, splitting runs that
     * straddle the boundaries.  This mirrors FsRtlRemoveLargeMcbEntry: it
     * does NOT renumber surviving VCNs, so the resulting MCB may have a
     * VCN gap where the removed range used to live (which our retrieval-
     * pointer walker and ConvertLargeMCBToDataRuns both tolerate as a
     * sparse hole). */
    ULONG i;
    LONGLONG EndVbn = Vbn + Count;
    for (i = 0; i < M->Count; ) {
        LONGLONG eVbn = M->Entries[i].Vbn;
        LONGLONG eEnd = eVbn + M->Entries[i].Count;
        if (eEnd <= Vbn || eVbn >= EndVbn) { i++; continue; }
        if (eVbn >= Vbn && eEnd <= EndVbn) {
            /* Fully inside the removed range — drop the entry. */
            ULONG j;
            for (j = i; j + 1 < M->Count; j++)
                M->Entries[j] = M->Entries[j + 1];
            M->Count--;
            continue;
        }
        if (eVbn < Vbn && eEnd > EndVbn) {
            /* Entry straddles both ends — split into two. */
            ULONG j;
            if (M->Count >= 1024) return;
            for (j = M->Count; j > i + 1; j--)
                M->Entries[j] = M->Entries[j - 1];
            M->Entries[i + 1].Vbn = EndVbn;
            M->Entries[i + 1].Lbn = (M->Entries[i].Lbn == -1) ? -1
                                    : M->Entries[i].Lbn + (EndVbn - eVbn);
            M->Entries[i + 1].Count = eEnd - EndVbn;
            M->Entries[i].Count = Vbn - eVbn;
            M->Count++;
            return;
        }
        if (eVbn < Vbn) {
            /* Trim tail */
            M->Entries[i].Count = Vbn - eVbn;
            i++;
            continue;
        }
        /* eEnd > EndVbn: trim head */
        {
            LONGLONG delta = EndVbn - eVbn;
            if (M->Entries[i].Lbn != -1) M->Entries[i].Lbn += delta;
            M->Entries[i].Vbn = EndVbn;
            M->Entries[i].Count -= delta;
            i++;
        }
    }
}

static inline BOOLEAN FsRtlLookupLargeMcbEntry(PLARGE_MCB M, LONGLONG Vbn,
    PLONGLONG Lbn, PLONGLONG CountFromLbn, PLONGLONG StartingLbn,
    PLONGLONG CountFromStartingLbn, PULONG Index)
{
    ULONG i;
    for (i = 0; i < M->Count; i++) {
        if (Vbn >= M->Entries[i].Vbn && Vbn < M->Entries[i].Vbn + M->Entries[i].Count) {
            LONGLONG off = Vbn - M->Entries[i].Vbn;
            LONGLONG entryLbn = M->Entries[i].Lbn;
            /* Sparse/hole entries carry Lbn == -1; the "+off into a hole" is
             * nonsensical so we return -1 verbatim.  Earlier versions of this
             * mock computed (-1 + off) which masked hole vs. real-run confusion
             * in callers.  Kernel FsRtl returns -1 for any Vbn that lands in
             * a sparse entry regardless of offset. */
            if (Lbn) *Lbn = (entryLbn == -1) ? -1 : entryLbn + off;
            if (CountFromLbn) *CountFromLbn = M->Entries[i].Count - off;
            if (StartingLbn) *StartingLbn = entryLbn;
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

static inline ULONG FsRtlNumberOfRunsInLargeMcb(PLARGE_MCB M)
{
    return M->Count;
}

/* FsRtl name matching */
static inline BOOLEAN FsRtlIsNameInExpression(PUNICODE_STRING Expr, PUNICODE_STRING Name,
    BOOLEAN IgnoreCase, PWCHAR UpcaseTable)
{
    /* Simplified: bare "*" matches everything (enumeration), else exact. */
    if (Expr->Length == sizeof(WCHAR) && Expr->Buffer[0] == L'*')
        return TRUE;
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

/* FSCTL retrieval-pointer types (normally in xdk/iotypes.h) */
typedef struct _STARTING_VCN_INPUT_BUFFER {
    LARGE_INTEGER StartingVcn;
} STARTING_VCN_INPUT_BUFFER, *PSTARTING_VCN_INPUT_BUFFER;

typedef struct _RETRIEVAL_POINTERS_BUFFER {
    ULONG ExtentCount;
    LARGE_INTEGER StartingVcn;
    struct {
        LARGE_INTEGER NextVcn;
        LARGE_INTEGER Lcn;
    } Extents[1];
} RETRIEVAL_POINTERS_BUFFER, *PRETRIEVAL_POINTERS_BUFFER;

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

/* FILE_LOCK stub (used in NTFS_FCB) */
typedef struct _FILE_LOCK { int dummy; } FILE_LOCK, *PFILE_LOCK;
#define FsRtlInitializeFileLock(L, C, U) memset((L), 0, sizeof(*(L)))
#define FsRtlUninitializeFileLock(L)

/* NOTIFY_SYNC stub (used in DEVICE_EXTENSION for FsRtlNotify* dir-change pkg) */
typedef struct _NOTIFY_SYNC { int dummy; } NOTIFY_SYNC, *PNOTIFY_SYNC;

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
    struct _FILE_OBJECT *RelatedFileObject;
} FILE_OBJECT, *PFILE_OBJECT;
#ifndef OBJ_NAME_PATH_SEPARATOR
#define OBJ_NAME_PATH_SEPARATOR ((WCHAR)L'\\')
#endif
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
typedef struct _SHARE_ACCESS {
    ULONG OpenCount; ULONG Readers; ULONG Writers; ULONG Deleters;
    ULONG SharedRead; ULONG SharedWrite; ULONG SharedDelete;
} SHARE_ACCESS, *PSHARE_ACCESS;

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
/* NT's MAXULONG is always 32-bit 0xffffffff; glibc's ULONG_MAX is the
 * 64-bit unsigned long max, which silently breaks `(ULONG)x == MAXULONG`
 * sentinel comparisons in the driver sources. */
#define MAXULONG 0xffffffff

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
/* glibc's wcscpy/wcscat/wcsncpy operate on 4-byte wchar_t; with the driver's
 * 2-byte WCHAR they truncate at the first character whose neighbour is NUL
 * (e.g. "\a..." copies as just "\").  Provide 2-byte versions. */
#define wcscpy(d,s) _mock_wcscpy(d,s)
#define wcscat(d,s) _mock_wcscat(d,s)
#define wcsncpy(d,s,n) _mock_wcsncpy(d,s,n)
static inline WCHAR *_mock_wcscpy(WCHAR *d, const WCHAR *s)
{
    WCHAR *r = d;
    while ((*d++ = *s++) != 0) ;
    return r;
}
static inline WCHAR *_mock_wcscat(WCHAR *d, const WCHAR *s)
{
    WCHAR *r = d;
    while (*d) d++;
    while ((*d++ = *s++) != 0) ;
    return r;
}
static inline WCHAR *_mock_wcsncpy(WCHAR *d, const WCHAR *s, size_t n)
{
    size_t i;
    for (i = 0; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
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

/* REPARSE_DATA_BUFFER / FILE_OBJECTID_BUFFER — normally in xdk/iotypes.h, but
 * the mock blocks the kernel headers, so supply just the pieces reparse.c and
 * objid.c actually reference. */
typedef struct _REPARSE_DATA_BUFFER {
    ULONG ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    union {
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            ULONG Flags;
            WCHAR PathBuffer[1];
        } SymbolicLinkReparseBuffer;
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            WCHAR PathBuffer[1];
        } MountPointReparseBuffer;
        struct {
            UCHAR DataBuffer[1];
        } GenericReparseBuffer;
    };
} REPARSE_DATA_BUFFER, *PREPARSE_DATA_BUFFER;
#ifndef REPARSE_DATA_BUFFER_HEADER_SIZE
#define REPARSE_DATA_BUFFER_HEADER_SIZE   FIELD_OFFSET(REPARSE_DATA_BUFFER, GenericReparseBuffer)
#endif
#ifndef MAXIMUM_REPARSE_DATA_BUFFER_SIZE
#define MAXIMUM_REPARSE_DATA_BUFFER_SIZE  (16 * 1024)
#endif

#ifndef GUID_DEFINED
#define GUID_DEFINED
typedef struct _GUID {
    ULONG Data1;
    USHORT Data2;
    USHORT Data3;
    UCHAR Data4[8];
} GUID, *LPGUID;
#endif
#ifndef IsEqualGUID
#define IsEqualGUID(a, b) (memcmp((a), (b), sizeof(GUID)) == 0)
#endif
typedef GUID UUID;
/* Opaque to the driver units the harness builds */
typedef PVOID PSECURITY_DESCRIPTOR;
typedef struct _ACCESS_STATE *PACCESS_STATE;
typedef struct _FILE_FULL_EA_INFORMATION {
    ULONG NextEntryOffset;
    UCHAR Flags;
    UCHAR EaNameLength;
    USHORT EaValueLength;
    CHAR EaName[1];
} FILE_FULL_EA_INFORMATION, *PFILE_FULL_EA_INFORMATION;
typedef struct _FILE_ZERO_DATA_INFORMATION {
    LARGE_INTEGER FileOffset;
    LARGE_INTEGER BeyondFinalZero;
} FILE_ZERO_DATA_INFORMATION, *PFILE_ZERO_DATA_INFORMATION;
typedef struct _FILE_ALLOCATED_RANGE_BUFFER {
    LARGE_INTEGER FileOffset;
    LARGE_INTEGER Length;
} FILE_ALLOCATED_RANGE_BUFFER, *PFILE_ALLOCATED_RANGE_BUFFER;
typedef struct _FILE_FS_CONTROL_INFORMATION {
    LARGE_INTEGER FreeSpaceStartFiltering;
    LARGE_INTEGER FreeSpaceThreshold;
    LARGE_INTEGER FreeSpaceStopFiltering;
    LARGE_INTEGER DefaultQuotaThreshold;
    LARGE_INTEGER DefaultQuotaLimit;
    ULONG FileSystemControlFlags;
} FILE_FS_CONTROL_INFORMATION, *PFILE_FS_CONTROL_INFORMATION;
/* Deterministic in the harness: a counter, so successive IDs differ */
static inline NTSTATUS ExUuidCreate(UUID *Uuid)
{
    static ULONG Counter;
    memset(Uuid, 0, sizeof(*Uuid));
    Uuid->Data1 = ++Counter;
    Uuid->Data4[7] = 0x5A;
    return STATUS_SUCCESS;
}

typedef struct _REPARSE_GUID_DATA_BUFFER {
    ULONG ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    GUID ReparseGuid;
    struct {
        UCHAR DataBuffer[1];
    } GenericReparseBuffer;
} REPARSE_GUID_DATA_BUFFER, *PREPARSE_GUID_DATA_BUFFER;
#ifndef REPARSE_GUID_DATA_BUFFER_HEADER_SIZE
#define REPARSE_GUID_DATA_BUFFER_HEADER_SIZE FIELD_OFFSET(REPARSE_GUID_DATA_BUFFER, GenericReparseBuffer)
#endif
#ifndef IO_REPARSE_TAG_RESERVED_ZERO
#define IO_REPARSE_TAG_RESERVED_ZERO 0
#define IO_REPARSE_TAG_RESERVED_ONE  1
#endif
#ifndef IO_REPARSE_TAG_MOUNT_POINT
#define IO_REPARSE_TAG_MOUNT_POINT   0xA0000003L
#endif
#ifndef IsReparseTagMicrosoft
#define IsReparseTagMicrosoft(x) ((x) & 0x80000000)
#endif

typedef struct _FILE_OBJECTID_BUFFER {
    UCHAR ObjectId[16];
    union {
        struct {
            UCHAR BirthVolumeId[16];
            UCHAR BirthObjectId[16];
            UCHAR DomainId[16];
        };
        UCHAR ExtendedInfo[48];
    };
} FILE_OBJECTID_BUFFER, *PFILE_OBJECTID_BUFFER;

/* USN journal types / constants (from xdk/iotypes.h, blocked by mock) */
typedef LONGLONG USN;
#ifndef MAXLONGLONG
#define MAXLONGLONG ((LONGLONG)0x7FFFFFFFFFFFFFFFLL)
#endif

typedef struct _USN_RECORD {
    ULONG RecordLength;
    USHORT MajorVersion;
    USHORT MinorVersion;
    ULONGLONG FileReferenceNumber;
    ULONGLONG ParentFileReferenceNumber;
    USN Usn;
    LARGE_INTEGER TimeStamp;
    ULONG Reason;
    ULONG SourceInfo;
    ULONG SecurityId;
    ULONG FileAttributes;
    USHORT FileNameLength;
    USHORT FileNameOffset;
    WCHAR FileName[1];
} USN_RECORD, *PUSN_RECORD;

typedef struct _USN_JOURNAL_DATA {
    ULONGLONG UsnJournalID;
    USN FirstUsn;
    USN NextUsn;
    USN LowestValidUsn;
    USN MaxUsn;
    ULONGLONG MaximumSize;
    ULONGLONG AllocationDelta;
} USN_JOURNAL_DATA, *PUSN_JOURNAL_DATA;

typedef struct _CREATE_USN_JOURNAL_DATA {
    ULONGLONG MaximumSize;
    ULONGLONG AllocationDelta;
} CREATE_USN_JOURNAL_DATA, *PCREATE_USN_JOURNAL_DATA;

typedef struct _READ_USN_JOURNAL_DATA {
    USN StartUsn;
    ULONG ReasonMask;
    ULONG ReturnOnlyOnClose;
    ULONGLONG Timeout;
    ULONGLONG BytesToWaitFor;
    ULONGLONG UsnJournalID;
} READ_USN_JOURNAL_DATA, *PREAD_USN_JOURNAL_DATA;

typedef struct _DELETE_USN_JOURNAL_DATA {
    ULONGLONG UsnJournalID;
    ULONG DeleteFlags;
} DELETE_USN_JOURNAL_DATA, *PDELETE_USN_JOURNAL_DATA;

typedef struct _MFT_ENUM_DATA {
    ULONGLONG StartFileReferenceNumber;
    USN LowUsn;
    USN HighUsn;
} MFT_ENUM_DATA, *PMFT_ENUM_DATA;

#define USN_REASON_DATA_OVERWRITE        (0x00000001)
#define USN_REASON_DATA_EXTEND           (0x00000002)
#define USN_REASON_DATA_TRUNCATION       (0x00000004)
#define USN_REASON_NAMED_DATA_OVERWRITE  (0x00000010)
#define USN_REASON_NAMED_DATA_EXTEND     (0x00000020)
#define USN_REASON_NAMED_DATA_TRUNCATION (0x00000040)
#define USN_REASON_FILE_CREATE           (0x00000100)
#define USN_REASON_FILE_DELETE           (0x00000200)
#define USN_REASON_EA_CHANGE             (0x00000400)
#define USN_REASON_SECURITY_CHANGE       (0x00000800)
#define USN_REASON_RENAME_OLD_NAME       (0x00001000)
#define USN_REASON_RENAME_NEW_NAME       (0x00002000)
#define USN_REASON_INDEXABLE_CHANGE      (0x00004000)
#define USN_REASON_BASIC_INFO_CHANGE     (0x00008000)
#define USN_REASON_HARD_LINK_CHANGE      (0x00010000)
#define USN_REASON_COMPRESSION_CHANGE    (0x00020000)
#define USN_REASON_ENCRYPTION_CHANGE     (0x00040000)
#define USN_REASON_OBJECT_ID_CHANGE      (0x00080000)
#define USN_REASON_REPARSE_POINT_CHANGE  (0x00100000)
#define USN_REASON_STREAM_CHANGE         (0x00200000)
#define USN_REASON_TRANSACTED_CHANGE     (0x00400000)
#define USN_REASON_CLOSE                 (0x80000000)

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

/* MMFLUSH_TYPE enum — must be defined before MmFlushImageSection */
typedef ULONG MMFLUSH_TYPE;
#define MmFlushForDelete 1
#define MmFlushForWrite  2

/* MmFlushImageSection / MmForceSectionClosed — no Mm subsystem in userspace */
static inline BOOLEAN MmFlushImageSection(PSECTION_OBJECT_POINTERS S, MMFLUSH_TYPE FlushType)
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

/* ---- Types/constants upstream's ntfs.h and core files need ----
 * Upstream's driver (blockdev.c IO-run engine) declares SAL-annotated
 * prototypes and embeds PMDL/KEVENT in NTFS_IO_CONTEXT.  None of these are
 * exercised in userspace: the IO-run engine is replaced by
 * upstream_io_shim.c.  All definitions are guarded so our tree (which may
 * define some of them itself) still builds. */
#ifndef _In_
#define _In_
#define _In_opt_
#define _In_z_
#define _Out_
#define _Out_opt_
#define _Inout_
#define _Inout_opt_
#define _Outptr_
#define _Outptr_opt_
#define _Out_writes_z_(n)
#define _Out_writes_bytes_(n)
#define _In_reads_bytes_(n)
#define _Must_inspect_result_
#define _Requires_lock_held_(l)
#define _Acquires_lock_(l)
#define _Releases_lock_(l)
#define _IRQL_requires_max_(l)
#define _Function_class_(c)
#define _Dispatch_type_(t)
#endif
typedef struct _MDL { struct _MDL *Next; SHORT Size; SHORT MdlFlags; PVOID StartVa; ULONG ByteCount; ULONG ByteOffset; } MDL, *PMDL;
typedef struct _KEVENT { LONG SignalState; } KEVENT, *PKEVENT;
#ifndef IRP_MJ_READ
#define IRP_MJ_READ            0x03
#define IRP_MJ_WRITE           0x04
#define IRP_MJ_FLUSH_BUFFERS   0x09
#endif
#ifndef STATUS_UNRECOGNIZED_VOLUME
#define STATUS_UNRECOGNIZED_VOLUME   ((NTSTATUS)0xC000014F)
#endif
#ifndef STATUS_UNEXPECTED_IO_ERROR
#define STATUS_UNEXPECTED_IO_ERROR   ((NTSTATUS)0xC00000E9)
#endif
#ifndef C_ASSERT
#define C_ASSERT(e) _Static_assert(e, #e)
#endif
#ifndef RTL_NUMBER_OF
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#endif
#define InsertHeadList(ListHead, Entry) do { \
    PLIST_ENTRY _Flink = (ListHead)->Flink; \
    (Entry)->Flink = _Flink; \
    (Entry)->Blink = (ListHead); \
    _Flink->Blink = (Entry); \
    (ListHead)->Flink = (Entry); \
} while (0)
/* Resources are no-op acquires that always succeed (see ERESOURCE above), so
 * every resource the single harness thread "acquired" is held by it. */
#define ExIsResourceAcquiredExclusiveLite(R) ((BOOLEAN)TRUE)
#define ExIsResourceAcquiredSharedLite(R) ((ULONG)1)
/* FSCTL codes and output buffers (xdk/winioctl; blocked with the kernel
 * headers).  Values are the public CTL_CODE(FILE_DEVICE_FILE_SYSTEM, ...). */
#ifndef FSCTL_LOCK_VOLUME
#define FSCTL_LOCK_VOLUME             0x00090018
#define FSCTL_UNLOCK_VOLUME           0x0009001C
#define FSCTL_DISMOUNT_VOLUME         0x00090020
#define FSCTL_IS_VOLUME_MOUNTED       0x00090028
#define FSCTL_GET_NTFS_VOLUME_DATA    0x00090064
#define FSCTL_GET_NTFS_FILE_RECORD    0x00090068
#define FSCTL_GET_VOLUME_BITMAP       0x0009006F
#define FSCTL_GET_RETRIEVAL_POINTERS  0x00090073
#define FSCTL_MOVE_FILE               0x00090074
#define FSCTL_ENUM_USN_DATA           0x000900B3
#define FSCTL_READ_USN_JOURNAL        0x000900BB
#define FSCTL_CREATE_USN_JOURNAL      0x000900E7
#define FSCTL_READ_FILE_USN_DATA      0x000900EB
#define FSCTL_WRITE_USN_CLOSE_RECORD  0x000900EF
#define FSCTL_EXTEND_VOLUME           0x000900F0
#define FSCTL_QUERY_USN_JOURNAL       0x000900F4
#define FSCTL_DELETE_USN_JOURNAL      0x000900F8
#endif
#ifndef _NTFS_VOLUME_DATA_BUFFER_DEFINED
#define _NTFS_VOLUME_DATA_BUFFER_DEFINED
typedef struct _NTFS_VOLUME_DATA_BUFFER {
    LARGE_INTEGER VolumeSerialNumber;
    LARGE_INTEGER NumberSectors;
    LARGE_INTEGER TotalClusters;
    LARGE_INTEGER FreeClusters;
    LARGE_INTEGER TotalReserved;
    ULONG BytesPerSector;
    ULONG BytesPerCluster;
    ULONG BytesPerFileRecordSegment;
    ULONG ClustersPerFileRecordSegment;
    LARGE_INTEGER MftValidDataLength;
    LARGE_INTEGER MftStartLcn;
    LARGE_INTEGER Mft2StartLcn;
    LARGE_INTEGER MftZoneStart;
    LARGE_INTEGER MftZoneEnd;
} NTFS_VOLUME_DATA_BUFFER, *PNTFS_VOLUME_DATA_BUFFER;
typedef struct _NTFS_EXTENDED_VOLUME_DATA {
    ULONG ByteCount;
    USHORT MajorVersion;
    USHORT MinorVersion;
} NTFS_EXTENDED_VOLUME_DATA, *PNTFS_EXTENDED_VOLUME_DATA;
typedef struct _NTFS_FILE_RECORD_INPUT_BUFFER {
    LARGE_INTEGER FileReferenceNumber;
} NTFS_FILE_RECORD_INPUT_BUFFER, *PNTFS_FILE_RECORD_INPUT_BUFFER;
typedef struct _NTFS_FILE_RECORD_OUTPUT_BUFFER {
    LARGE_INTEGER FileReferenceNumber;
    ULONG FileRecordLength;
    UCHAR FileRecordBuffer[1];
} NTFS_FILE_RECORD_OUTPUT_BUFFER, *PNTFS_FILE_RECORD_OUTPUT_BUFFER;
typedef struct _STARTING_LCN_INPUT_BUFFER {
    LARGE_INTEGER StartingLcn;
} STARTING_LCN_INPUT_BUFFER, *PSTARTING_LCN_INPUT_BUFFER;
typedef struct _VOLUME_BITMAP_BUFFER {
    LARGE_INTEGER StartingLcn;
    LARGE_INTEGER BitmapSize;
    UCHAR Buffer[1];
} VOLUME_BITMAP_BUFFER, *PVOLUME_BITMAP_BUFFER;
#endif
/* Single-threaded harness: critical regions (APC disabling) are no-ops. */
#define KeEnterCriticalRegion() ((void)0)
#define KeLeaveCriticalRegion() ((void)0)

/* Now include the patched ntfs.h (with DRIVER_DISPATCH lines removed) */
#undef NTFS_H
#include <ntfs.h>

#endif /* _NTFS_MOCK_H_ */

/* ---- additions for driver head-sync (2026-07-05, chkdsk work) ---- */
#ifndef STATUS_NO_MORE_FILES
#define STATUS_NO_MORE_FILES         ((NTSTATUS)0x80000006)
#endif
#ifndef STATUS_NO_SUCH_FILE
#define STATUS_NO_SUCH_FILE          ((NTSTATUS)0xC000000F)
#endif
#ifndef STATUS_CANNOT_DELETE
#define STATUS_CANNOT_DELETE         ((NTSTATUS)0xC0000121)
#endif
#ifndef STATUS_DIRECTORY_NOT_EMPTY
#define STATUS_DIRECTORY_NOT_EMPTY   ((NTSTATUS)0xC0000101)
#endif
#ifndef STATUS_TOO_MANY_LINKS
#define STATUS_TOO_MANY_LINKS        ((NTSTATUS)0xC0000265)
#endif
#ifndef STATUS_NOT_A_DIRECTORY
#define STATUS_NOT_A_DIRECTORY       ((NTSTATUS)0xC0000103)
#endif
#ifndef MAXUSHORT
#define MAXUSHORT                    0xffff
#endif
#ifndef RTL_CONSTANT_STRING
#define RTL_CONSTANT_STRING(s) { sizeof(s) - sizeof((s)[0]), sizeof(s), (PWSTR)(s) }
#endif
