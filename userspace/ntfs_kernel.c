/*
 * Out-of-line NT kernel routines for the userspace NTFS harness.
 *
 * ntfs_mock.h declares every kernel routine the driver calls; what the real
 * DDK makes inline or a macro stays there, everything else is defined here.
 * A routine is either
 *
 *   - implemented: its semantics are simple and single-threaded-safe (pool,
 *     strings, bitmaps, MCBs, SIDs/ACLs/security descriptors, dispatcher
 *     events, IRP/MDL allocation), or it keeps exactly the behaviour the
 *     mock gave it before it moved here because passing tests exercise it;
 *   - or ABORTING: it has real semantics the harness does not model (the
 *     cache manager's data paths, the I/O manager's request paths, FsRtl
 *     notification and byte-range locks, the security reference monitor,
 *     the registry, the object manager...).  It prints
 *     "ntfs_kernel: unimplemented <Name> called" and aborts, so no test can
 *     pass by accident through a stub; implement it when a test needs it.
 *
 * Not here, because the gate compiles the tree's real sdk/lib/rtl sources:
 * RtlCompressBuffer / RtlDecompressBuffer / RtlGetCompressionWorkSpaceSize
 * (compress.c) and RtlIsNameInExpression (name.c), behind
 * FsRtlIsNameInExpression.
 *
 * Compiled with the driver's MOCK_CFLAGS (so ntfs_mock.h and ntfs.h are
 * force-included) into the gate's libshim.a.
 */

#define NTFS_KERNEL_UNIMPLEMENTED() \
    do { fprintf(stderr, "ntfs_kernel: unimplemented %s called\n", __func__); abort(); } while (0)

/* ======================================================================
 * Exceptions
 * ====================================================================== */
VOID NTAPI ExRaiseStatus(NTSTATUS Status)
{
    /* In userspace a raise has no handler to land in */
    fprintf(stderr, "ExRaiseStatus(%lx)\n", (unsigned long)Status);
    abort();
}

/* ======================================================================
 * IRQL, spin locks, dispatcher objects, threads (single-threaded harness)
 * ====================================================================== */
KIRQL NTAPI KeAcquireSpinLockRaiseToDpc(PKSPIN_LOCK SpinLock)
{
    (void)SpinLock;
    return PASSIVE_LEVEL;
}

VOID NTAPI KeReleaseSpinLock(PKSPIN_LOCK SpinLock, KIRQL NewIrql)
{
    (void)SpinLock; (void)NewIrql;
}

VOID NTAPI KeInitializeEvent(PRKEVENT Event, EVENT_TYPE Type, BOOLEAN State)
{
    Event->Header.Type = (Type == NotificationEvent) ? EventNotificationObject
                                                     : EventSynchronizationObject;
    Event->Header.Absolute = 0;
    Event->Header.Size = sizeof(KEVENT) / sizeof(ULONG);
    Event->Header.Inserted = 0;
    Event->Header.SignalState = State;
    InitializeListHead(&Event->Header.WaitListHead);
}

/* No other thread can be waiting: setting the state is all there is to do */
LONG NTAPI KeSetEvent(PRKEVENT Event, KPRIORITY Increment, BOOLEAN Wait)
{
    LONG Previous = Event->Header.SignalState;
    (void)Increment; (void)Wait;
    Event->Header.SignalState = 1;
    return Previous;
}

VOID NTAPI KeClearEvent(PRKEVENT Event)
{
    Event->Header.SignalState = 0;
}

LONG NTAPI KeResetEvent(PRKEVENT Event)
{
    LONG Previous = Event->Header.SignalState;
    Event->Header.SignalState = 0;
    return Previous;
}

/*
 * A wait on an event: satisfied when it is signaled (a synchronization event
 * is reset by the wait), STATUS_TIMEOUT for a zero timeout otherwise.  Any
 * other wait could only be satisfied by another thread, which the harness
 * does not have: that is a deadlock, so it aborts.
 */
NTSTATUS NTAPI KeWaitForSingleObject(PVOID Object, KWAIT_REASON WaitReason,
                                     KPROCESSOR_MODE WaitMode, BOOLEAN Alertable,
                                     PLARGE_INTEGER Timeout)
{
    PKEVENT Event = (PKEVENT)Object;
    (void)WaitReason; (void)WaitMode; (void)Alertable;

    if (Event->Header.Type != EventNotificationObject &&
        Event->Header.Type != EventSynchronizationObject)
    {
        fprintf(stderr, "ntfs_kernel: KeWaitForSingleObject on a non-event object (type %u)\n",
                Event->Header.Type);
        abort();
    }
    if (Event->Header.SignalState != 0)
    {
        if (Event->Header.Type == EventSynchronizationObject)
            Event->Header.SignalState = 0;
        return STATUS_SUCCESS;
    }
    if (Timeout != NULL && Timeout->QuadPart == 0)
        return STATUS_TIMEOUT;
    fprintf(stderr, "ntfs_kernel: KeWaitForSingleObject would block forever "
                    "(unsignaled event, single-threaded harness)\n");
    abort();
}

/* Single-threaded harness: critical regions (APC disabling) are no-ops */
VOID NTAPI KeEnterCriticalRegion(VOID) { }
VOID NTAPI KeLeaveCriticalRegion(VOID) { }

/* The one harness thread and its process: stable, distinct identities */
static struct { ULONG_PTR Opaque[64]; } HarnessThread, HarnessProcess;

PKTHREAD NTAPI KeGetCurrentThread(VOID)
{
    return (PKTHREAD)&HarnessThread;
}

PEPROCESS NTAPI IoGetCurrentProcess(VOID)
{
    return (PEPROCESS)&HarnessProcess;
}


/* ======================================================================
 * Executive resources.  The harness is one thread, which owns whatever it
 * acquired; ownership is counted so the driver's own ASSERTs on it hold or
 * fail as they would in the kernel.  What can only deadlock in the kernel
 * aborts here:
 *   - an exclusive acquire, with Wait, of a resource the thread holds shared
 *     only (ERESOURCEs do not upgrade);
 *   - releasing a resource the thread does not hold;
 *   - using a resource ExInitializeResourceLite never initialized.
 * ====================================================================== */
#define ERESOURCE_MAGIC 0x52455321   /* 'RES!' */

static void
ResourceCheck(PERESOURCE Resource, const char *Op)
{
    if (Resource->Magic != ERESOURCE_MAGIC)
    {
        fprintf(stderr, "ntfs_kernel: %s on an uninitialized ERESOURCE %p\n", Op, Resource);
        abort();
    }
}

NTSTATUS NTAPI ExInitializeResourceLite(PERESOURCE Resource)
{
    memset(Resource, 0, sizeof(*Resource));
    Resource->Magic = ERESOURCE_MAGIC;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI ExDeleteResourceLite(PERESOURCE Resource)
{
    ResourceCheck(Resource, "ExDeleteResourceLite");
    if (Resource->ExclusiveCount || Resource->SharedCount)
    {
        fprintf(stderr, "ntfs_kernel: ExDeleteResourceLite on a held resource %p (%ld/%ld)\n",
                Resource, (long)Resource->ExclusiveCount, (long)Resource->SharedCount);
        abort();
    }
    Resource->Magic = 0;
    return STATUS_SUCCESS;
}

BOOLEAN NTAPI ExAcquireResourceExclusiveLite(PERESOURCE Resource, BOOLEAN Wait)
{
    ResourceCheck(Resource, "ExAcquireResourceExclusiveLite");
    if (Resource->ExclusiveCount == 0 && Resource->SharedCount != 0)
    {
        if (!Wait)
            return FALSE;
        fprintf(stderr, "ntfs_kernel: exclusive acquire of ERESOURCE %p held shared by the same "
                "thread: deadlock\n", Resource);
        abort();
    }
    Resource->ExclusiveCount++;
    return TRUE;
}

BOOLEAN NTAPI ExAcquireResourceSharedLite(PERESOURCE Resource, BOOLEAN Wait)
{
    (void)Wait;
    ResourceCheck(Resource, "ExAcquireResourceSharedLite");
    /* The exclusive owner may acquire shared: it counts as exclusive. */
    if (Resource->ExclusiveCount != 0)
        Resource->ExclusiveCount++;
    else
        Resource->SharedCount++;
    return TRUE;
}

BOOLEAN NTAPI ExAcquireSharedStarveExclusive(PERESOURCE Resource, BOOLEAN Wait)
{
    return ExAcquireResourceSharedLite(Resource, Wait);
}

VOID FASTCALL ExReleaseResourceLite(PERESOURCE Resource)
{
    ResourceCheck(Resource, "ExReleaseResourceLite");
    if (Resource->ExclusiveCount != 0)
        Resource->ExclusiveCount--;
    else if (Resource->SharedCount != 0)
        Resource->SharedCount--;
    else
    {
        fprintf(stderr, "ntfs_kernel: ExReleaseResourceLite of ERESOURCE %p not held\n", Resource);
        abort();
    }
}

VOID NTAPI ExReleaseResourceForThreadLite(PERESOURCE Resource, ERESOURCE_THREAD ResourceThreadId)
{
    (void)ResourceThreadId;
    ExReleaseResourceLite(Resource);
}

BOOLEAN NTAPI ExIsResourceAcquiredExclusiveLite(PERESOURCE Resource)
{
    ResourceCheck(Resource, "ExIsResourceAcquiredExclusiveLite");
    return Resource->ExclusiveCount != 0;
}

ULONG NTAPI ExIsResourceAcquiredSharedLite(PERESOURCE Resource)
{
    ResourceCheck(Resource, "ExIsResourceAcquiredSharedLite");
    return (ULONG)(Resource->ExclusiveCount + Resource->SharedCount);
}

/* ======================================================================
 * Pool, lookaside lists, work items, UUIDs
 * ====================================================================== */
PVOID NTAPI ExAllocatePoolWithTag(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    (void)PoolType; (void)Tag;
    return calloc(1, NumberOfBytes);
}

PVOID NTAPI ExAllocatePool(POOL_TYPE PoolType, SIZE_T NumberOfBytes)
{
    (void)PoolType;
    return calloc(1, NumberOfBytes);
}

VOID NTAPI ExFreePoolWithTag(PVOID P, ULONG Tag)
{
    (void)Tag;
    free(P);
}

VOID NTAPI ExFreePool(PVOID P)
{
    free(P);
}

VOID NTAPI ExInitializeNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside,
                                           PALLOCATE_FUNCTION Allocate, PFREE_FUNCTION Free,
                                           ULONG Flags, SIZE_T Size, ULONG Tag, USHORT Depth)
{
    (void)Allocate; (void)Free; (void)Flags; (void)Tag; (void)Depth;
    Lookaside->Size = Size;
}

VOID NTAPI ExDeleteNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside)
{
    (void)Lookaside;
}


/* Deterministic in the harness: a counter, so successive IDs differ */
NTSTATUS NTAPI ExUuidCreate(UUID *Uuid)
{
    static ULONG Counter;
    memset(Uuid, 0, sizeof(*Uuid));
    Uuid->Data1 = ++Counter;
    Uuid->Data4[7] = 0x5A;
    return STATUS_SUCCESS;
}

/* ======================================================================
 * Rtl: memory and strings
 * ====================================================================== */
SIZE_T NTAPI RtlCompareMemory(const VOID *Source1, const VOID *Source2, SIZE_T Length)
{
    const UCHAR *p1 = (const UCHAR *)Source1, *p2 = (const UCHAR *)Source2;
    SIZE_T i;
    for (i = 0; i < Length; i++)
        if (p1[i] != p2[i]) break;
    return i;
}

VOID NTAPI RtlInitUnicodeString(PUNICODE_STRING Dst, PCWSTR Src)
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

VOID NTAPI RtlInitString(PSTRING Dst, PCSTR Src)
{
    if (Src) {
        Dst->Length = (USHORT)strlen((const char *)Src);
        Dst->MaximumLength = Dst->Length + 1;
        Dst->Buffer = (PCHAR)Src;
    } else {
        Dst->Length = Dst->MaximumLength = 0;
        Dst->Buffer = NULL;
    }
}

VOID NTAPI RtlFreeUnicodeString(PUNICODE_STRING S)
{
    if (S->Buffer) { free(S->Buffer); S->Buffer = NULL; }
    S->Length = S->MaximumLength = 0;
}

/* ASCII case folding, as the mock always did */
LONG NTAPI RtlCompareUnicodeString(PCUNICODE_STRING S1, PCUNICODE_STRING S2, BOOLEAN CaseInsensitive)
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

BOOLEAN NTAPI RtlEqualUnicodeString(PCUNICODE_STRING S1, PCUNICODE_STRING S2, BOOLEAN CaseInsensitive)
{
    if (S1->Length != S2->Length) return FALSE;
    return RtlCompareUnicodeString(S1, S2, CaseInsensitive) == 0;
}

/* ASCII upcasing, the same folding the Unicode routines use */
CHAR NTAPI RtlUpperChar(CHAR Character)
{
    return (Character >= 'a' && Character <= 'z') ? (CHAR)(Character - 32) : Character;
}

BOOLEAN NTAPI RtlEqualString(const STRING *S1, const STRING *S2, BOOLEAN CaseInsensitive)
{
    USHORT i;
    if (S1->Length != S2->Length) return FALSE;
    for (i = 0; i < S1->Length; i++) {
        CHAR c1 = S1->Buffer[i], c2 = S2->Buffer[i];
        if (CaseInsensitive) {
            c1 = RtlUpperChar(c1);
            c2 = RtlUpperChar(c2);
        }
        if (c1 != c2) return FALSE;
    }
    return TRUE;
}

/* ASCII folding, the same RtlUpcaseUnicodeString below does */
WCHAR NTAPI RtlUpcaseUnicodeChar(WCHAR c)
{
    return (c >= 'a' && c <= 'z') ? c - 32 : c;
}

NTSTATUS NTAPI RtlUpcaseUnicodeString(PUNICODE_STRING Dst, PCUNICODE_STRING Src, BOOLEAN Alloc)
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

/*
 * sdk/lib/rtl/dos8dot3.c's RtlIsNameLegalDOS8Dot3.  The upcased OEM form it
 * checks is the harness's: ASCII upcasing, and anything beyond ASCII is
 * unmappable (RtlUpcaseUnicodeStringToCountedOemString fails), so not 8.3.
 */
BOOLEAN NTAPI RtlIsNameLegalDOS8Dot3(PCUNICODE_STRING Name, POEM_STRING OemName,
                                     PBOOLEAN NameContainsSpaces)
{
    static const char Illegal[] = "*?<>|\"+=,;[]:/\\\345";
    int Dot = -1;
    int i;
    char Buffer[12];
    OEM_STRING OemString;
    BOOLEAN GotSpace = FALSE;
    ULONG Length = Name->Length / sizeof(WCHAR);

    if (!OemName)
    {
        OemString.Length = sizeof(Buffer);
        OemString.MaximumLength = sizeof(Buffer);
        OemString.Buffer = (PCHAR)Buffer;
        OemName = &OemString;
    }

    /* RtlUpcaseUnicodeStringToCountedOemString(OemName, Name, FALSE) */
    if (Length > OemName->MaximumLength || OemName->Buffer == NULL)
        return FALSE;
    for (i = 0; i < (int)Length; i++)
    {
        WCHAR c = RtlUpcaseUnicodeChar(Name->Buffer[i]);
        if (c > 0x7F) return FALSE;
        OemName->Buffer[i] = (CHAR)c;
    }
    OemName->Length = (USHORT)Length;

    if (OemName->Length > 12) return FALSE;

    /* a starting . is invalid, except for . and .. */
    if (OemName->Length != 0 && OemName->Buffer[0] == '.')
    {
        if (OemName->Length != 1 && (OemName->Length != 2 || OemName->Buffer[1] != '.')) return FALSE;
        if (NameContainsSpaces) *NameContainsSpaces = FALSE;
        return TRUE;
    }

    for (i = 0; i < OemName->Length; i++)
    {
        switch (OemName->Buffer[i])
        {
            case ' ':
                /* leading/trailing spaces not allowed */
                if (!i || i == OemName->Length - 1 || OemName->Buffer[i + 1] == '.') return FALSE;
                GotSpace = TRUE;
                break;

            case '.':
                if (Dot != -1) return FALSE;
                Dot = i;
                break;

            default:
                if (strchr(Illegal, OemName->Buffer[i])) return FALSE;
                break;
        }
    }
    /* file part at most 8, extension at most 3, dot not last */
    if (Dot == -1)
    {
        if (OemName->Length > 8) return FALSE;
    }
    else
    {
        if (Dot > 8 || (OemName->Length - Dot > 4) || Dot == OemName->Length - 1) return FALSE;
    }

    if (NameContainsSpaces) *NameContainsSpaces = GotSpace;
    return TRUE;
}

/* ======================================================================
 * Rtl: bitmaps
 * ====================================================================== */
#define BIT_IS_SET(B, i) (((B)->Buffer[(i) / 32] >> ((i) % 32)) & 1)

VOID NTAPI RtlInitializeBitMap(PRTL_BITMAP B, PULONG Buffer, ULONG Size)
{
    B->Buffer = Buffer;
    B->SizeOfBitMap = Size;
}

VOID NTAPI RtlSetBits(PRTL_BITMAP B, ULONG Start, ULONG Count)
{
    ULONG i;
    for (i = Start; i < Start + Count; i++)
        B->Buffer[i / 32] |= (1u << (i % 32));
}

VOID NTAPI RtlClearBits(PRTL_BITMAP B, ULONG Start, ULONG Count)
{
    ULONG i;
    for (i = Start; i < Start + Count; i++)
        B->Buffer[i / 32] &= ~(1u << (i % 32));
}

VOID NTAPI RtlSetAllBits(PRTL_BITMAP B)
{
    memset(B->Buffer, 0xFF, ((B->SizeOfBitMap + 31) / 32) * sizeof(ULONG));
}

VOID NTAPI RtlClearAllBits(PRTL_BITMAP B)
{
    memset(B->Buffer, 0, ((B->SizeOfBitMap + 31) / 32) * sizeof(ULONG));
}

/* Length of the run of bits equal to Value starting at Start, capped at the
 * bitmap end and at MaxLength */
static ULONG BitmapRunLength(PRTL_BITMAP B, ULONG Start, ULONG MaxLength, ULONG Value)
{
    ULONG i;
    for (i = Start; i < B->SizeOfBitMap && i - Start < MaxLength; i++)
        if (BIT_IS_SET(B, i) != Value) break;
    return i - Start;
}

BOOLEAN NTAPI RtlAreBitsClear(PRTL_BITMAP B, ULONG Start, ULONG Length)
{
    if (Start + Length > B->SizeOfBitMap || Start + Length <= Start)
        return FALSE;
    return BitmapRunLength(B, Start, Length, 0) >= Length;
}

BOOLEAN NTAPI RtlAreBitsSet(PRTL_BITMAP B, ULONG Start, ULONG Length)
{
    if (Start + Length > B->SizeOfBitMap || Start + Length <= Start)
        return FALSE;
    return BitmapRunLength(B, Start, Length, 1) >= Length;
}

ULONG NTAPI RtlNumberOfSetBits(PRTL_BITMAP B)
{
    ULONG i, n = 0;
    for (i = 0; i < B->SizeOfBitMap; i++)
        n += BIT_IS_SET(B, i);
    return n;
}

ULONG NTAPI RtlNumberOfClearBits(PRTL_BITMAP B)
{
    return B->SizeOfBitMap - RtlNumberOfSetBits(B);
}

/* The mock's search, unchanged: the first run of Count clear bits at or
 * after the hint (no wrap-around to the start of the bitmap) */
ULONG NTAPI RtlFindClearBitsAndSet(PRTL_BITMAP B, ULONG Count, ULONG Hint)
{
    ULONG i, run = 0, start = Hint;
    for (i = Hint; i < B->SizeOfBitMap; i++) {
        if (!BIT_IS_SET(B, i)) {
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

/* As sdk/lib/rtl/bitmap.c: skip the set run at FromIndex, return the clear
 * run that follows */
ULONG NTAPI RtlFindNextForwardRunClear(PRTL_BITMAP B, ULONG FromIndex, PULONG StartingRunIndex)
{
    ULONG Length;
    if (FromIndex >= B->SizeOfBitMap) {
        *StartingRunIndex = FromIndex;
        return 0;
    }
    Length = BitmapRunLength(B, FromIndex, MAXULONG, 1);
    *StartingRunIndex = FromIndex + Length;
    return BitmapRunLength(B, FromIndex + Length, MAXULONG, 0);
}

/* The longest clear run; *StartingIndex is left alone when there is none */
ULONG NTAPI RtlFindLongestRunClear(PRTL_BITMAP B, PULONG StartingIndex)
{
    ULONG Number, Index, Max = 0, From = 0;
    while ((Number = RtlFindNextForwardRunClear(B, From, &Index)) != 0) {
        if (Number > Max) {
            Max = Number;
            *StartingIndex = Index;
        }
        From = Index + Number;
    }
    return Max;
}

/* ======================================================================
 * Rtl: SIDs, ACLs, security descriptors (logic as sdk/lib/rtl sid.c,
 * acl.c, sd.c, access.c)
 * ====================================================================== */
BOOLEAN NTAPI RtlValidSid(PSID Sid_)
{
    PISID Sid = Sid_;
    if (Sid && (((Sid->Revision & 0xF) != SID_REVISION) ||
                (Sid->SubAuthorityCount > SID_MAX_SUB_AUTHORITIES)))
        return FALSE;
    return TRUE;
}

ULONG NTAPI RtlLengthRequiredSid(ULONG SubAuthorityCount)
{
    return (ULONG)(FIELD_OFFSET(SID, SubAuthority) + SubAuthorityCount * sizeof(ULONG));
}

ULONG NTAPI RtlLengthSid(PSID Sid_)
{
    PISID Sid = Sid_;
    return RtlLengthRequiredSid(Sid->SubAuthorityCount);
}

BOOLEAN NTAPI RtlEqualSid(PSID Sid1_, PSID Sid2_)
{
    PISID Sid1 = Sid1_, Sid2 = Sid2_;
    ULONG Length;
    if (Sid1->Revision != Sid2->Revision ||
        Sid1->SubAuthorityCount != Sid2->SubAuthorityCount)
        return FALSE;
    Length = RtlLengthSid(Sid1);
    return memcmp(Sid1, Sid2, Length) == 0;
}

NTSTATUS NTAPI RtlCopySid(ULONG DestinationSidLength, PSID DestinationSid, PSID SourceSid)
{
    ULONG SidLength = RtlLengthSid(SourceSid);
    if (SidLength > DestinationSidLength) return STATUS_BUFFER_TOO_SMALL;
    memmove(DestinationSid, SourceSid, SidLength);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlInitializeSid(PSID Sid_, PSID_IDENTIFIER_AUTHORITY IdentifierAuthority,
                                UCHAR SubAuthorityCount)
{
    PISID Sid = Sid_;
    Sid->Revision = SID_REVISION;
    Sid->SubAuthorityCount = SubAuthorityCount;
    Sid->IdentifierAuthority = *IdentifierAuthority;
    return STATUS_SUCCESS;
}

PULONG NTAPI RtlSubAuthoritySid(PSID Sid_, ULONG SubAuthority)
{
    PISID Sid = Sid_;
    return &Sid->SubAuthority[SubAuthority];
}

NTSTATUS NTAPI RtlCreateAcl(PACL Acl, ULONG AclSize, ULONG AclRevision)
{
    if (AclSize < sizeof(ACL)) return STATUS_BUFFER_TOO_SMALL;
    if (AclRevision < MIN_ACL_REVISION || AclRevision > MAX_ACL_REVISION ||
        AclSize > MAXUSHORT)
        return STATUS_INVALID_PARAMETER;
    Acl->AclSize = (USHORT)((AclSize + 3) & ~3u);
    Acl->AclRevision = (UCHAR)AclRevision;
    Acl->AceCount = 0;
    Acl->Sbz1 = 0;
    Acl->Sbz2 = 0;
    return STATUS_SUCCESS;
}

/* Object ACE layout, for RtlValidAcl */
typedef struct _MOCK_KNOWN_OBJECT_ACE {
    ACE_HEADER Header;
    ACCESS_MASK Mask;
    ULONG Flags;
    ULONG SidStart;
} MOCK_KNOWN_OBJECT_ACE;
#define ACE_OBJECT_TYPE_PRESENT           0x1
#define ACE_INHERITED_OBJECT_TYPE_PRESENT 0x2

BOOLEAN NTAPI RtlValidAcl(PACL Acl)
{
    PACE_HEADER Ace;
    PISID Sid;
    ULONG i, GuidSize;

    if (Acl->AclRevision < MIN_ACL_REVISION || Acl->AclRevision > MAX_ACL_REVISION)
        return FALSE;
    if ((Acl->AclSize & 1) != 0)
        return FALSE;
    if (Acl->AclSize < sizeof(ACL))
        return FALSE;

    Ace = (PACE_HEADER)((ULONG_PTR)Acl + sizeof(ACL));
    for (i = 0; i < Acl->AceCount; i++)
    {
        if ((ULONG_PTR)Ace + sizeof(ACE_HEADER) >= (ULONG_PTR)Acl + Acl->AclSize)
            return FALSE;
        if ((Ace->AceSize & 1) != 0)
            return FALSE;
        if ((ULONG_PTR)Ace + Ace->AceSize > (ULONG_PTR)Acl + Acl->AclSize)
            return FALSE;

        if (Ace->AceType <= ACCESS_MAX_MS_V2_ACE_TYPE)
        {
            if ((Ace->AceSize & 3) != 0 || Ace->AceSize < sizeof(ACE_HEADER))
                return FALSE;
            Sid = (PISID)&((PACCESS_ALLOWED_ACE)Ace)->SidStart;
            if (Sid->Revision != SID_REVISION || Sid->SubAuthorityCount > SID_MAX_SUB_AUTHORITIES)
                return FALSE;
            if (Ace->AceSize < sizeof(ACE_HEADER) + RtlLengthSid(Sid))
                return FALSE;
        }
        else if (Ace->AceType == ACCESS_ALLOWED_OBJECT_ACE_TYPE ||
                 Ace->AceType == ACCESS_DENIED_OBJECT_ACE_TYPE)
        {
            ULONG Flags;
            if (Acl->AclRevision < ACL_REVISION4)
                return FALSE;
            if ((Ace->AceSize & 3) != 0 || Ace->AceSize < sizeof(MOCK_KNOWN_OBJECT_ACE))
                return FALSE;
            GuidSize = 0;
            Flags = ((MOCK_KNOWN_OBJECT_ACE *)Ace)->Flags;
            if (Flags & ACE_OBJECT_TYPE_PRESENT) GuidSize += sizeof(GUID);
            if (Flags & ACE_INHERITED_OBJECT_TYPE_PRESENT) GuidSize += sizeof(GUID);
            Sid = (PISID)((ULONG_PTR)&((MOCK_KNOWN_OBJECT_ACE *)Ace)->SidStart + GuidSize);
            if (Sid->Revision != SID_REVISION || Sid->SubAuthorityCount > SID_MAX_SUB_AUTHORITIES)
                return FALSE;
            if (Ace->AceSize < (sizeof(MOCK_KNOWN_OBJECT_ACE) - sizeof(ULONG)) + GuidSize +
                               RtlLengthSid(Sid))
                return FALSE;
        }
        else if (Ace->AceType == ACCESS_ALLOWED_COMPOUND_ACE_TYPE ||
                 (Ace->AceType >= ACCESS_MIN_MS_OBJECT_ACE_TYPE &&
                  Ace->AceType <= ACCESS_MAX_MS_OBJECT_ACE_TYPE))
        {
            /* Accepted as ReactOS does */
        }
        else if (Ace->AceSize < sizeof(ACE_HEADER))
        {
            return FALSE;
        }
        Ace = (PACE_HEADER)((ULONG_PTR)Ace + Ace->AceSize);
    }
    return TRUE;
}

static BOOLEAN RtlpFirstFreeAce(PACL Acl, PACE_HEADER *FirstFreeAce)
{
    PACE_HEADER Current = (PACE_HEADER)(Acl + 1);
    ULONG_PTR AclEnd = (ULONG_PTR)Acl + Acl->AclSize;
    ULONG i;

    *FirstFreeAce = NULL;
    for (i = 0; i < Acl->AceCount; i++)
    {
        if ((ULONG_PTR)Current >= AclEnd) return FALSE;
        Current = (PACE_HEADER)((ULONG_PTR)Current + Current->AceSize);
    }
    if ((ULONG_PTR)Current <= AclEnd) *FirstFreeAce = Current;
    return TRUE;
}

static NTSTATUS RtlpAddKnownAce(PACL Acl, ULONG Revision, ULONG Flags, ACCESS_MASK AccessMask,
                                PSID Sid, UCHAR Type)
{
    PACCESS_ALLOWED_ACE Ace;
    ULONG AceSize, InvalidFlags;

    if (!RtlValidSid(Sid)) return STATUS_INVALID_SID;
    if (Acl->AclRevision > ACL_REVISION4 || Revision > ACL_REVISION4)
        return STATUS_REVISION_MISMATCH;
    if (Revision < Acl->AclRevision) Revision = Acl->AclRevision;

    if (Type == SYSTEM_AUDIT_ACE_TYPE)
        InvalidFlags = Flags & ~(VALID_INHERIT_FLAGS | SUCCESSFUL_ACCESS_ACE_FLAG |
                                 FAILED_ACCESS_ACE_FLAG);
    else
        InvalidFlags = Flags & ~VALID_INHERIT_FLAGS;
    if (InvalidFlags != 0) return STATUS_INVALID_PARAMETER;

    if (!RtlValidAcl(Acl)) return STATUS_INVALID_ACL;
    if (!RtlpFirstFreeAce(Acl, (PACE_HEADER *)&Ace)) return STATUS_INVALID_ACL;

    /* sizeof(ACE) in ReactOS is the header + Mask + SidStart, i.e. this */
    AceSize = RtlLengthSid(Sid) + FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart);
    if (!Ace || (ULONG_PTR)Ace + AceSize > (ULONG_PTR)Acl + Acl->AclSize)
        return STATUS_ALLOTTED_SPACE_EXCEEDED;

    Ace->Header.AceFlags = (UCHAR)Flags;
    Ace->Header.AceType = Type;
    Ace->Header.AceSize = (USHORT)AceSize;
    Ace->Mask = AccessMask;
    RtlCopySid(RtlLengthSid(Sid), &Ace->SidStart, Sid);

    Acl->AceCount++;
    Acl->AclRevision = (UCHAR)Revision;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlAddAccessAllowedAce(PACL Acl, ULONG AceRevision, ACCESS_MASK AccessMask, PSID Sid)
{
    return RtlpAddKnownAce(Acl, AceRevision, 0, AccessMask, Sid, ACCESS_ALLOWED_ACE_TYPE);
}

NTSTATUS NTAPI RtlAddAccessAllowedAceEx(PACL Acl, ULONG AceRevision, ULONG AceFlags,
                                        ACCESS_MASK AccessMask, PSID Sid)
{
    return RtlpAddKnownAce(Acl, AceRevision, AceFlags, AccessMask, Sid, ACCESS_ALLOWED_ACE_TYPE);
}

NTSTATUS NTAPI RtlAddAccessDeniedAceEx(PACL Acl, ULONG AceRevision, ULONG AceFlags,
                                       ACCESS_MASK AccessMask, PSID Sid)
{
    return RtlpAddKnownAce(Acl, AceRevision, AceFlags, AccessMask, Sid, ACCESS_DENIED_ACE_TYPE);
}

NTSTATUS NTAPI RtlGetAce(PACL Acl, ULONG AceIndex, PVOID *Ace)
{
    PACE_HEADER Current;
    ULONG i;

    *Ace = NULL;
    if (Acl->AclRevision < MIN_ACL_REVISION || Acl->AclRevision > MAX_ACL_REVISION ||
        AceIndex >= Acl->AceCount)
        return STATUS_INVALID_PARAMETER;
    Current = (PACE_HEADER)(Acl + 1);
    for (i = 0; i < AceIndex; i++)
    {
        if ((ULONG_PTR)Current >= (ULONG_PTR)Acl + Acl->AclSize)
            return STATUS_INVALID_PARAMETER;
        Current = (PACE_HEADER)((ULONG_PTR)Current + Current->AceSize);
    }
    if ((ULONG_PTR)Current >= (ULONG_PTR)Acl + Acl->AclSize)
        return STATUS_INVALID_PARAMETER;
    *Ace = Current;
    return STATUS_SUCCESS;
}

/* Component accessors for either SD form (ntoskrnl's SepGet*FromDescriptor) */
static PSID SdOwner(PISECURITY_DESCRIPTOR Sd)
{
    if (Sd->Control & SE_SELF_RELATIVE) {
        PISECURITY_DESCRIPTOR_RELATIVE Rel = (PISECURITY_DESCRIPTOR_RELATIVE)Sd;
        return Rel->Owner ? (PSID)((ULONG_PTR)Sd + Rel->Owner) : NULL;
    }
    return Sd->Owner;
}
static PSID SdGroup(PISECURITY_DESCRIPTOR Sd)
{
    if (Sd->Control & SE_SELF_RELATIVE) {
        PISECURITY_DESCRIPTOR_RELATIVE Rel = (PISECURITY_DESCRIPTOR_RELATIVE)Sd;
        return Rel->Group ? (PSID)((ULONG_PTR)Sd + Rel->Group) : NULL;
    }
    return Sd->Group;
}
static PACL SdDacl(PISECURITY_DESCRIPTOR Sd)
{
    if (!(Sd->Control & SE_DACL_PRESENT)) return NULL;
    if (Sd->Control & SE_SELF_RELATIVE) {
        PISECURITY_DESCRIPTOR_RELATIVE Rel = (PISECURITY_DESCRIPTOR_RELATIVE)Sd;
        return Rel->Dacl ? (PACL)((ULONG_PTR)Sd + Rel->Dacl) : NULL;
    }
    return Sd->Dacl;
}
static PACL SdSacl(PISECURITY_DESCRIPTOR Sd)
{
    if (!(Sd->Control & SE_SACL_PRESENT)) return NULL;
    if (Sd->Control & SE_SELF_RELATIVE) {
        PISECURITY_DESCRIPTOR_RELATIVE Rel = (PISECURITY_DESCRIPTOR_RELATIVE)Sd;
        return Rel->Sacl ? (PACL)((ULONG_PTR)Sd + Rel->Sacl) : NULL;
    }
    return Sd->Sacl;
}
#define ULONG_ROUND_UP(x) (((x) + sizeof(ULONG) - 1) & ~(sizeof(ULONG) - 1))

NTSTATUS NTAPI RtlCreateSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor, ULONG Revision)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    memset(Sd, 0, sizeof(*Sd));
    Sd->Revision = SECURITY_DESCRIPTOR_REVISION;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlSetOwnerSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor, PSID Owner,
                                             BOOLEAN OwnerDefaulted)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    if (Sd->Control & SE_SELF_RELATIVE) return STATUS_INVALID_SECURITY_DESCR;
    Sd->Owner = Owner;
    Sd->Control &= ~SE_OWNER_DEFAULTED;
    if (OwnerDefaulted) Sd->Control |= SE_OWNER_DEFAULTED;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlSetGroupSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor, PSID Group,
                                             BOOLEAN GroupDefaulted)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    if (Sd->Control & SE_SELF_RELATIVE) return STATUS_INVALID_SECURITY_DESCR;
    Sd->Group = Group;
    Sd->Control &= ~SE_GROUP_DEFAULTED;
    if (GroupDefaulted) Sd->Control |= SE_GROUP_DEFAULTED;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlSetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                            BOOLEAN DaclPresent, PACL Dacl, BOOLEAN DaclDefaulted)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    if (Sd->Control & SE_SELF_RELATIVE) return STATUS_INVALID_SECURITY_DESCR;
    if (!DaclPresent) {
        Sd->Control &= ~SE_DACL_PRESENT;
        return STATUS_SUCCESS;
    }
    Sd->Dacl = Dacl;
    Sd->Control |= SE_DACL_PRESENT;
    Sd->Control &= ~SE_DACL_DEFAULTED;
    if (DaclDefaulted) Sd->Control |= SE_DACL_DEFAULTED;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlGetOwnerSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor, PSID *Owner,
                                             PBOOLEAN OwnerDefaulted)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    *Owner = SdOwner(Sd);
    *OwnerDefaulted = (Sd->Control & SE_OWNER_DEFAULTED) == SE_OWNER_DEFAULTED;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlGetGroupSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor, PSID *Group,
                                             PBOOLEAN GroupDefaulted)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    *Group = SdGroup(Sd);
    *GroupDefaulted = (Sd->Control & SE_GROUP_DEFAULTED) == SE_GROUP_DEFAULTED;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlGetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                            PBOOLEAN DaclPresent, PACL *Dacl,
                                            PBOOLEAN DaclDefaulted)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    *DaclPresent = (Sd->Control & SE_DACL_PRESENT) == SE_DACL_PRESENT;
    if (*DaclPresent) {
        *Dacl = SdDacl(Sd);
        *DaclDefaulted = (Sd->Control & SE_DACL_DEFAULTED) == SE_DACL_DEFAULTED;
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlGetSaclSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                            PBOOLEAN SaclPresent, PACL *Sacl,
                                            PBOOLEAN SaclDefaulted)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    *SaclPresent = (Sd->Control & SE_SACL_PRESENT) == SE_SACL_PRESENT;
    if (*SaclPresent) {
        *Sacl = SdSacl(Sd);
        *SaclDefaulted = (Sd->Control & SE_SACL_DEFAULTED) == SE_SACL_DEFAULTED;
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI RtlGetControlSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                               PSECURITY_DESCRIPTOR_CONTROL Control, PULONG Revision)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    *Revision = Sd->Revision;
    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return STATUS_UNKNOWN_REVISION;
    *Control = Sd->Control;
    return STATUS_SUCCESS;
}

ULONG NTAPI RtlLengthSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    PSID Owner, Group;
    PACL Dacl, Sacl;
    ULONG Length = (Sd->Control & SE_SELF_RELATIVE) ? sizeof(SECURITY_DESCRIPTOR_RELATIVE)
                                                    : sizeof(SECURITY_DESCRIPTOR);
    if ((Owner = SdOwner(Sd))) Length += ULONG_ROUND_UP(RtlLengthSid(Owner));
    if ((Group = SdGroup(Sd))) Length += ULONG_ROUND_UP(RtlLengthSid(Group));
    if ((Dacl = SdDacl(Sd))) Length += ULONG_ROUND_UP(Dacl->AclSize);
    if ((Sacl = SdSacl(Sd))) Length += ULONG_ROUND_UP(Sacl->AclSize);
    return Length;
}

/* RtlMakeSelfRelativeSD's layout: header, SACL, DACL, owner, group */
NTSTATUS NTAPI RtlAbsoluteToSelfRelativeSD(PSECURITY_DESCRIPTOR AbsoluteSecurityDescriptor,
                                           PSECURITY_DESCRIPTOR SelfRelativeSecurityDescriptor,
                                           PULONG BufferLength)
{
    PISECURITY_DESCRIPTOR Sd = AbsoluteSecurityDescriptor;
    PISECURITY_DESCRIPTOR_RELATIVE RelSd = SelfRelativeSecurityDescriptor;
    PSID Owner = SdOwner(Sd), Group = SdGroup(Sd);
    PACL Dacl = SdDacl(Sd), Sacl = SdSacl(Sd);
    ULONG OwnerLength = Owner ? ULONG_ROUND_UP(RtlLengthSid(Owner)) : 0;
    ULONG GroupLength = Group ? ULONG_ROUND_UP(RtlLengthSid(Group)) : 0;
    ULONG DaclLength = Dacl ? ULONG_ROUND_UP(Dacl->AclSize) : 0;
    ULONG SaclLength = Sacl ? ULONG_ROUND_UP(Sacl->AclSize) : 0;
    ULONG TotalLength;
    ULONG_PTR Current;

    if (Sd->Control & SE_SELF_RELATIVE) return STATUS_BAD_DESCRIPTOR_FORMAT;

    TotalLength = sizeof(SECURITY_DESCRIPTOR_RELATIVE) + OwnerLength + GroupLength +
                  SaclLength + DaclLength;
    if (*BufferLength < TotalLength) {
        *BufferLength = TotalLength;
        return STATUS_BUFFER_TOO_SMALL;
    }

    memset(RelSd, 0, TotalLength);
    memcpy(RelSd, Sd, FIELD_OFFSET(SECURITY_DESCRIPTOR_RELATIVE, Owner));
    Current = (ULONG_PTR)(RelSd + 1);
    if (SaclLength) {
        memcpy((PVOID)Current, Sacl, SaclLength);
        RelSd->Sacl = (ULONG)(Current - (ULONG_PTR)RelSd);
        Current += SaclLength;
    }
    if (DaclLength) {
        memcpy((PVOID)Current, Dacl, DaclLength);
        RelSd->Dacl = (ULONG)(Current - (ULONG_PTR)RelSd);
        Current += DaclLength;
    }
    if (OwnerLength) {
        memcpy((PVOID)Current, Owner, OwnerLength);
        RelSd->Owner = (ULONG)(Current - (ULONG_PTR)RelSd);
        Current += OwnerLength;
    }
    if (GroupLength) {
        memcpy((PVOID)Current, Group, GroupLength);
        RelSd->Group = (ULONG)(Current - (ULONG_PTR)RelSd);
    }
    RelSd->Control |= SE_SELF_RELATIVE;
    return STATUS_SUCCESS;
}

BOOLEAN NTAPI RtlValidSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor)
{
    PISECURITY_DESCRIPTOR Sd = SecurityDescriptor;
    PSID Owner, Group;
    PACL Dacl, Sacl;

    if (Sd->Revision != SECURITY_DESCRIPTOR_REVISION) return FALSE;
    Owner = SdOwner(Sd);
    if (Owner && !RtlValidSid(Owner)) return FALSE;
    Group = SdGroup(Sd);
    if (Group && !RtlValidSid(Group)) return FALSE;
    Dacl = SdDacl(Sd);
    if (Dacl && !RtlValidAcl(Dacl)) return FALSE;
    Sacl = SdSacl(Sd);
    if (Sacl && !RtlValidAcl(Sacl)) return FALSE;
    return TRUE;
}

static BOOLEAN RtlpValidateSDOffsetAndSize(ULONG Offset, ULONG Length, ULONG MinLength,
                                           PULONG MaxLength)
{
    *MaxLength = 0;
    if (Offset < sizeof(SECURITY_DESCRIPTOR_RELATIVE)) return FALSE;
    if (Offset >= Length) return FALSE;
    if (Length - Offset < MinLength) return FALSE;
    if ((Offset & (sizeof(ULONG) - 1)) != 0) return FALSE;
    *MaxLength = Length - Offset;
    return TRUE;
}

BOOLEAN NTAPI RtlValidRelativeSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptorInput,
                                                 ULONG SecurityDescriptorLength,
                                                 SECURITY_INFORMATION RequiredInformation)
{
    PISECURITY_DESCRIPTOR_RELATIVE Sd = SecurityDescriptorInput;
    PSID Sid;
    PACL Acl;
    ULONG Length;

    if (SecurityDescriptorLength < sizeof(SECURITY_DESCRIPTOR_RELATIVE) ||
        Sd->Revision != SECURITY_DESCRIPTOR_REVISION ||
        !(Sd->Control & SE_SELF_RELATIVE))
        return FALSE;

    if (Sd->Owner) {
        if (!RtlpValidateSDOffsetAndSize(Sd->Owner, SecurityDescriptorLength, sizeof(SID), &Length))
            return FALSE;
        Sid = (PSID)((ULONG_PTR)Sd + Sd->Owner);
        if (!RtlValidSid(Sid) || Length < RtlLengthSid(Sid)) return FALSE;
    } else if (RequiredInformation & OWNER_SECURITY_INFORMATION) {
        return FALSE;
    }

    if (Sd->Group) {
        if (!RtlpValidateSDOffsetAndSize(Sd->Group, SecurityDescriptorLength, sizeof(SID), &Length))
            return FALSE;
        Sid = (PSID)((ULONG_PTR)Sd + Sd->Group);
        if (!RtlValidSid(Sid) || Length < RtlLengthSid(Sid)) return FALSE;
    } else if (RequiredInformation & GROUP_SECURITY_INFORMATION) {
        return FALSE;
    }

    /* A present but NULL DACL/SACL (offset 0) is valid */
    if ((Sd->Control & SE_DACL_PRESENT) && Sd->Dacl != 0) {
        if (!RtlpValidateSDOffsetAndSize(Sd->Dacl, SecurityDescriptorLength, sizeof(ACL), &Length))
            return FALSE;
        Acl = (PACL)((ULONG_PTR)Sd + Sd->Dacl);
        if (!RtlValidAcl(Acl) || Length < Acl->AclSize) return FALSE;
    }
    if ((Sd->Control & SE_SACL_PRESENT) && Sd->Sacl != 0) {
        if (!RtlpValidateSDOffsetAndSize(Sd->Sacl, SecurityDescriptorLength, sizeof(ACL), &Length))
            return FALSE;
        Acl = (PACL)((ULONG_PTR)Sd + Sd->Sacl);
        if (!RtlValidAcl(Acl) || Length < Acl->AclSize) return FALSE;
    }
    return TRUE;
}

VOID NTAPI RtlMapGenericMask(PACCESS_MASK AccessMask, const GENERIC_MAPPING *GenericMapping)
{
    if (*AccessMask & GENERIC_READ) *AccessMask |= GenericMapping->GenericRead;
    if (*AccessMask & GENERIC_WRITE) *AccessMask |= GenericMapping->GenericWrite;
    if (*AccessMask & GENERIC_EXECUTE) *AccessMask |= GenericMapping->GenericExecute;
    if (*AccessMask & GENERIC_ALL) *AccessMask |= GenericMapping->GenericAll;
    *AccessMask &= ~(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);
}

/* SeExports: the well-known SIDs and privilege LUIDs ntoskrnl publishes */
#define MOCK_SID(name, auth, count, ...) \
    static struct { UCHAR Revision, SubAuthorityCount; SID_IDENTIFIER_AUTHORITY Auth; \
                    ULONG Sub[count]; } name = { SID_REVISION, count, { auth }, { __VA_ARGS__ } }
MOCK_SID(SidNull,          SECURITY_NULL_SID_AUTHORITY,    1, 0);
MOCK_SID(SidWorld,         SECURITY_WORLD_SID_AUTHORITY,   1, SECURITY_WORLD_RID);
MOCK_SID(SidLocal,         SECURITY_LOCAL_SID_AUTHORITY,   1, 0);
MOCK_SID(SidCreatorOwner,  SECURITY_CREATOR_SID_AUTHORITY, 1, 0);
MOCK_SID(SidCreatorGroup,  SECURITY_CREATOR_SID_AUTHORITY, 1, 1);
MOCK_SID(SidNtAuthority,   SECURITY_NT_AUTHORITY,          0);
MOCK_SID(SidDialup,        SECURITY_NT_AUTHORITY,          1, 1);
MOCK_SID(SidNetwork,       SECURITY_NT_AUTHORITY,          1, 2);
MOCK_SID(SidBatch,         SECURITY_NT_AUTHORITY,          1, 3);
MOCK_SID(SidInteractive,   SECURITY_NT_AUTHORITY,          1, 4);
MOCK_SID(SidAnonymous,     SECURITY_NT_AUTHORITY,          1, 7);
MOCK_SID(SidAuthenticated, SECURITY_NT_AUTHORITY,          1, 11);
MOCK_SID(SidRestricted,    SECURITY_NT_AUTHORITY,          1, 12);
MOCK_SID(SidLocalSystem,   SECURITY_NT_AUTHORITY,          1, SECURITY_LOCAL_SYSTEM_RID);
MOCK_SID(SidLocalService,  SECURITY_NT_AUTHORITY,          1, 19);
MOCK_SID(SidNetworkService, SECURITY_NT_AUTHORITY,         1, 20);
MOCK_SID(SidAdmins,        SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS);
MOCK_SID(SidUsers,         SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_USERS);
MOCK_SID(SidGuests,        SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, 0x222);
MOCK_SID(SidPowerUsers,    SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, 0x223);
MOCK_SID(SidAccountOps,    SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, 0x224);
MOCK_SID(SidSystemOps,     SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, 0x225);
MOCK_SID(SidPrintOps,      SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, 0x226);
MOCK_SID(SidBackupOps,     SECURITY_NT_AUTHORITY,          2, SECURITY_BUILTIN_DOMAIN_RID, 0x227);

#define PRIV(n) { (n), 0 }
static SE_EXPORTS HarnessSeExports = {
    .SeCreateTokenPrivilege = PRIV(SE_CREATE_TOKEN_PRIVILEGE),
    .SeAssignPrimaryTokenPrivilege = PRIV(SE_ASSIGNPRIMARYTOKEN_PRIVILEGE),
    .SeLockMemoryPrivilege = PRIV(SE_LOCK_MEMORY_PRIVILEGE),
    .SeIncreaseQuotaPrivilege = PRIV(SE_INCREASE_QUOTA_PRIVILEGE),
    .SeUnsolicitedInputPrivilege = PRIV(6),
    .SeTcbPrivilege = PRIV(SE_TCB_PRIVILEGE),
    .SeSecurityPrivilege = PRIV(SE_SECURITY_PRIVILEGE),
    .SeTakeOwnershipPrivilege = PRIV(SE_TAKE_OWNERSHIP_PRIVILEGE),
    .SeLoadDriverPrivilege = PRIV(SE_LOAD_DRIVER_PRIVILEGE),
    .SeCreatePagefilePrivilege = PRIV(SE_CREATE_PAGEFILE_PRIVILEGE),
    .SeIncreaseBasePriorityPrivilege = PRIV(SE_INC_BASE_PRIORITY_PRIVILEGE),
    .SeSystemProfilePrivilege = PRIV(SE_SYSTEM_PROFILE_PRIVILEGE),
    .SeSystemtimePrivilege = PRIV(SE_SYSTEMTIME_PRIVILEGE),
    .SeProfileSingleProcessPrivilege = PRIV(SE_PROF_SINGLE_PROCESS_PRIVILEGE),
    .SeCreatePermanentPrivilege = PRIV(SE_CREATE_PERMANENT_PRIVILEGE),
    .SeBackupPrivilege = PRIV(SE_BACKUP_PRIVILEGE),
    .SeRestorePrivilege = PRIV(SE_RESTORE_PRIVILEGE),
    .SeShutdownPrivilege = PRIV(SE_SHUTDOWN_PRIVILEGE),
    .SeDebugPrivilege = PRIV(SE_DEBUG_PRIVILEGE),
    .SeAuditPrivilege = PRIV(SE_AUDIT_PRIVILEGE),
    .SeSystemEnvironmentPrivilege = PRIV(SE_SYSTEM_ENVIRONMENT_PRIVILEGE),
    .SeChangeNotifyPrivilege = PRIV(SE_CHANGE_NOTIFY_PRIVILEGE),
    .SeRemoteShutdownPrivilege = PRIV(SE_REMOTE_SHUTDOWN_PRIVILEGE),
    .SeNullSid = &SidNull,
    .SeWorldSid = &SidWorld,
    .SeLocalSid = &SidLocal,
    .SeCreatorOwnerSid = &SidCreatorOwner,
    .SeCreatorGroupSid = &SidCreatorGroup,
    .SeNtAuthoritySid = &SidNtAuthority,
    .SeDialupSid = &SidDialup,
    .SeNetworkSid = &SidNetwork,
    .SeBatchSid = &SidBatch,
    .SeInteractiveSid = &SidInteractive,
    .SeLocalSystemSid = &SidLocalSystem,
    .SeAliasAdminsSid = &SidAdmins,
    .SeAliasUsersSid = &SidUsers,
    .SeAliasGuestsSid = &SidGuests,
    .SeAliasPowerUsersSid = &SidPowerUsers,
    .SeAliasAccountOpsSid = &SidAccountOps,
    .SeAliasSystemOpsSid = &SidSystemOps,
    .SeAliasPrintOpsSid = &SidPrintOps,
    .SeAliasBackupOpsSid = &SidBackupOps,
    .SeAuthenticatedUsersSid = &SidAuthenticated,
    .SeRestrictedSid = &SidRestricted,
    .SeAnonymousLogonSid = &SidAnonymous,
    .SeUndockPrivilege = PRIV(SE_UNDOCK_PRIVILEGE),
    .SeSyncAgentPrivilege = PRIV(SE_SYNC_AGENT_PRIVILEGE),
    .SeEnableDelegationPrivilege = PRIV(SE_ENABLE_DELEGATION_PRIVILEGE),
    .SeLocalServiceSid = &SidLocalService,
    .SeNetworkServiceSid = &SidNetworkService,
    .SeManageVolumePrivilege = PRIV(SE_MANAGE_VOLUME_PRIVILEGE),
    .SeImpersonatePrivilege = PRIV(SE_IMPERSONATE_PRIVILEGE),
    .SeCreateGlobalPrivilege = PRIV(SE_CREATE_GLOBAL_PRIVILEGE),
    .SeTrustedCredManAccessPrivilege = PRIV(SE_TRUSTED_CREDMAN_ACCESS_PRIVILEGE),
    .SeRelabelPrivilege = PRIV(SE_RELABEL_PRIVILEGE),
    .SeIncreaseWorkingSetPrivilege = PRIV(SE_INC_WORKING_SET_PRIVILEGE),
    .SeTimeZonePrivilege = PRIV(SE_TIME_ZONE_PRIVILEGE),
    .SeCreateSymbolicLinkPrivilege = PRIV(SE_CREATE_SYMBOLIC_LINK_PRIVILEGE),
};
PSE_EXPORTS SeExports = &HarnessSeExports;

/* ======================================================================
 * Security reference monitor, tokens: no subjects in the harness
 * ====================================================================== */

/* ======================================================================
 * Registry, object manager: not modelled
 * ====================================================================== */

static struct { ULONG_PTR Opaque[16]; } HarnessFileObjectType;
static POBJECT_TYPE HarnessFileObjectTypePtr = (POBJECT_TYPE)&HarnessFileObjectType;
POBJECT_TYPE *IoFileObjectType = &HarnessFileObjectTypePtr;


/* ======================================================================
 * I/O manager
 * ====================================================================== */
#define IO_TYPE_IRP 6
#define IO_TYPE_MDL 0x0a   /* unused by the harness; MDLs carry no Type field */

/* IoAllocateIrp + IoInitializeIrp: the stack locations follow the IRP */
PIRP NTAPI IoAllocateIrp(CCHAR StackSize, BOOLEAN ChargeQuota)
{
    USHORT Size = IoSizeOfIrp(StackSize);
    PIRP Irp;
    (void)ChargeQuota;

    Irp = calloc(1, Size);
    if (Irp == NULL) return NULL;
    Irp->Type = IO_TYPE_IRP;
    Irp->Size = Size;
    Irp->StackCount = StackSize;
    Irp->CurrentLocation = StackSize + 1;
    Irp->ApcEnvironment = 0;
    InitializeListHead(&Irp->ThreadListEntry);
    Irp->Tail.Overlay.CurrentStackLocation = ((PIO_STACK_LOCATION)(Irp + 1)) + StackSize;
    return Irp;
}

VOID NTAPI IoFreeIrp(PIRP Irp)
{
    free(Irp);
}

/* IoAllocateMdl + MmInitializeMdl; a primary MDL becomes Irp->MdlAddress,
 * a secondary one is chained at the end */
PMDL NTAPI IoAllocateMdl(PVOID VirtualAddress, ULONG Length, BOOLEAN SecondaryBuffer,
                         BOOLEAN ChargeQuota, PIRP Irp)
{
    ULONG Pages = (ULONG)((BYTE_OFFSET(VirtualAddress) + (ULONG_PTR)Length + PAGE_SIZE - 1) >> PAGE_SHIFT);
    SIZE_T Size = sizeof(MDL) + Pages * sizeof(PFN_NUMBER);
    PMDL Mdl;
    (void)ChargeQuota;

    Mdl = calloc(1, Size);
    if (Mdl == NULL) return NULL;
    Mdl->Next = NULL;
    Mdl->Size = (CSHORT)Size;
    Mdl->MdlFlags = 0;
    Mdl->StartVa = PAGE_ALIGN(VirtualAddress);
    Mdl->ByteOffset = BYTE_OFFSET(VirtualAddress);
    Mdl->ByteCount = Length;

    if (Irp) {
        if (SecondaryBuffer) {
            PMDL p = Irp->MdlAddress;
            while (p->Next) p = p->Next;
            p->Next = Mdl;
        } else {
            Irp->MdlAddress = Mdl;
        }
    }
    return Mdl;
}

VOID NTAPI IoFreeMdl(PMDL Mdl)
{
    free(Mdl);
}

VOID NTAPI MmBuildMdlForNonPagedPool(PMDL Mdl)
{
    Mdl->MappedSystemVa = (PCHAR)Mdl->StartVa + Mdl->ByteOffset;
    Mdl->MdlFlags |= MDL_SOURCE_IS_NONPAGED_POOL;
}



/* IoCreateStreamFileObjectEx's file object, without the object manager: the
 * handle it creates and closes leaves nothing behind but the references on
 * the device and its VPB. */
#ifndef IO_TYPE_FILE
#define IO_TYPE_FILE 5
#endif
PFILE_OBJECT NTAPI IoCreateStreamFileObject(PFILE_OBJECT FileObject, PDEVICE_OBJECT DeviceObject)
{
    PFILE_OBJECT Created;

    if (FileObject) DeviceObject = FileObject->DeviceObject;
    ASSERT(DeviceObject != NULL);
    InterlockedIncrement(&DeviceObject->ReferenceCount);

    Created = calloc(1, sizeof(FILE_OBJECT));
    if (Created == NULL)
        ExRaiseStatus(STATUS_INSUFFICIENT_RESOURCES);
    Created->DeviceObject = DeviceObject;
    Created->Type = IO_TYPE_FILE;
    Created->Size = sizeof(FILE_OBJECT);
    Created->Flags = FO_STREAM_FILE | FO_HANDLE_CREATED;
    KeInitializeEvent(&Created->Event, SynchronizationEvent, FALSE);
    if (DeviceObject->Vpb)
        InterlockedIncrement((PLONG)&DeviceObject->Vpb->ReferenceCount);
    /* Its handle is closed at once: the caller's reference remains, and
     * ObDereferenceObject of it sends IRP_MJ_CLOSE (ntfs_iomgr.c). */
    HarnessRegisterFileObject(Created);
    return Created;
}


/* The per-thread top-level IRP: one thread, one slot */
static PIRP HarnessTopLevelIrp;
PIRP NTAPI IoGetTopLevelIrp(VOID)
{
    return HarnessTopLevelIrp;
}
VOID NTAPI IoSetTopLevelIrp(PIRP Irp)
{
    HarnessTopLevelIrp = Irp;
}

PGENERIC_MAPPING NTAPI IoGetFileObjectGenericMapping(VOID)
{
    static GENERIC_MAPPING IopFileMapping = {
        FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS
    };
    return &IopFileMapping;
}


VOID NTAPI IoAcquireVpbSpinLock(PKIRQL Irql)
{
    *Irql = PASSIVE_LEVEL;
}
VOID NTAPI IoReleaseVpbSpinLock(KIRQL Irql)
{
    (void)Irql;
}

/* Every harness address is a valid "user" address: only the checks that do
 * not depend on the address space remain (alignment, wrap-around) */
VOID NTAPI ProbeForRead(const VOID *Address, SIZE_T Length, ULONG Alignment)
{
    if (Length == 0) return;
    if (((ULONG_PTR)Address & (Alignment - 1)) != 0)
        ExRaiseStatus(STATUS_DATATYPE_MISALIGNMENT);
    if ((ULONG_PTR)Address + Length - 1 < (ULONG_PTR)Address)
        ExRaiseStatus(STATUS_ACCESS_VIOLATION);
}
VOID NTAPI ProbeForWrite(PVOID Address, SIZE_T Length, ULONG Alignment)
{
    ProbeForRead(Address, Length, Alignment);
}

/* ======================================================================
 * Memory manager: no sections in userspace
 * ====================================================================== */

/* ======================================================================
 * Cache manager
 * ====================================================================== */
BOOLEAN NTAPI CcMapData(PFILE_OBJECT FileObject, PLARGE_INTEGER FileOffset, ULONG Length,
                        ULONG Flags, PVOID *Bcb, PVOID *Buffer)
{ NTFS_KERNEL_UNIMPLEMENTED(); }
VOID NTAPI CcUnpinData(PVOID Bcb)
{ NTFS_KERNEL_UNIMPLEMENTED(); }

/* ======================================================================
 * FsRtl: large MCBs (a sorted, coalescing run array)
 * ====================================================================== */
VOID NTAPI FsRtlInitializeLargeMcb(PLARGE_MCB Mcb, POOL_TYPE PoolType)
{
    (void)PoolType;
    memset(Mcb, 0, sizeof(*Mcb));
}

VOID NTAPI FsRtlUninitializeLargeMcb(PLARGE_MCB Mcb)
{
    (void)Mcb;
}

/* Remove all entries with Vbn >= V, and trim partial entries */
VOID NTAPI FsRtlTruncateLargeMcb(PLARGE_MCB M, LONGLONG V)
{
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

BOOLEAN NTAPI FsRtlAddLargeMcbEntry(PLARGE_MCB M, LONGLONG Vbn, LONGLONG Lbn, LONGLONG Count)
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

    if (M->Count >= RTL_NUMBER_OF(M->Entries)) {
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

VOID NTAPI FsRtlRemoveLargeMcbEntry(PLARGE_MCB M, LONGLONG Vbn, LONGLONG Count)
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
            /* Fully inside the removed range -- drop the entry. */
            ULONG j;
            for (j = i; j + 1 < M->Count; j++)
                M->Entries[j] = M->Entries[j + 1];
            M->Count--;
            continue;
        }
        if (eVbn < Vbn && eEnd > EndVbn) {
            /* Entry straddles both ends -- split into two. */
            ULONG j;
            if (M->Count >= RTL_NUMBER_OF(M->Entries)) return;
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

BOOLEAN NTAPI FsRtlLookupLargeMcbEntry(PLARGE_MCB M, LONGLONG Vbn, PLONGLONG Lbn,
                                       PLONGLONG CountFromLbn, PLONGLONG StartingLbn,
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

BOOLEAN NTAPI FsRtlLookupLastLargeMcbEntry(PLARGE_MCB M, PLONGLONG Vbn, PLONGLONG Lbn)
{
    ULONG i;
    if (M->Count == 0) return FALSE;
    i = M->Count - 1;
    *Vbn = M->Entries[i].Vbn + M->Entries[i].Count - 1;
    *Lbn = M->Entries[i].Lbn + M->Entries[i].Count - 1;
    return TRUE;
}

BOOLEAN NTAPI FsRtlGetNextLargeMcbEntry(PLARGE_MCB M, ULONG Index, PLONGLONG Vbn,
                                        PLONGLONG Lbn, PLONGLONG Count)
{
    if (Index >= M->Count) return FALSE;
    *Vbn = M->Entries[Index].Vbn;
    *Lbn = M->Entries[Index].Lbn;
    *Count = M->Entries[Index].Count;
    return TRUE;
}

ULONG NTAPI FsRtlNumberOfRunsInLargeMcb(PLARGE_MCB M)
{
    return M->Count;
}

/* ======================================================================
 * FsRtl: name support
 * ====================================================================== */
/* ntoskrnl exports RtlIsNameInExpression under this name */
BOOLEAN NTAPI FsRtlIsNameInExpression(PUNICODE_STRING Expression, PUNICODE_STRING Name,
                                      BOOLEAN IgnoreCase, PWCHAR UpcaseTable)
{
    return RtlIsNameInExpression(Expression, Name, IgnoreCase, UpcaseTable);
}

BOOLEAN NTAPI FsRtlDoesNameContainWildCards(PUNICODE_STRING Name)
{
    USHORT i;
    for (i = 0; i < Name->Length / sizeof(WCHAR); i++) {
        WCHAR c = Name->Buffer[i];
        if (c == '*' || c == '?' || c == '"' || c == '<' || c == '>')
            return TRUE;
    }
    return FALSE;
}

VOID NTAPI FsRtlDissectName(UNICODE_STRING Path, PUNICODE_STRING First, PUNICODE_STRING Remaining)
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

/* ======================================================================
 * FsRtl: byte-range locks, change notification, filter callbacks
 * ====================================================================== */
/* An empty lock: no ranges are held until FsRtlProcessFileLock (aborting) */
VOID NTAPI FsRtlInitializeFileLock(PFILE_LOCK FileLock,
                                   PCOMPLETE_LOCK_IRP_ROUTINE CompleteLockIrpRoutine,
                                   PUNLOCK_ROUTINE UnlockRoutine)
{
    memset(FileLock, 0, sizeof(*FileLock));
    FileLock->CompleteLockIrpRoutine = CompleteLockIrpRoutine;
    FileLock->UnlockRoutine = UnlockRoutine;
}

VOID NTAPI FsRtlUninitializeFileLock(PFILE_LOCK FileLock)
{
    (void)FileLock;
}

NTSTATUS NTAPI FsRtlProcessFileLock(PFILE_LOCK FileLock, PIRP Irp, PVOID Context)
{ NTFS_KERNEL_UNIMPLEMENTED(); }

VOID NTAPI FsRtlNotifyFullChangeDirectory(PNOTIFY_SYNC NotifySync, PLIST_ENTRY NotifyList,
                                          PVOID FsContext, PSTRING FullDirectoryName,
                                          BOOLEAN WatchTree, BOOLEAN IgnoreBuffer,
                                          ULONG CompletionFilter, PIRP NotifyIrp,
                                          PCHECK_FOR_TRAVERSE_ACCESS TraverseCallback,
                                          PSECURITY_SUBJECT_CONTEXT SubjectContext)
{ NTFS_KERNEL_UNIMPLEMENTED(); }
