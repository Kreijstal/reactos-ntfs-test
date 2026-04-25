/*
 * Generic-dispatcher wait path — exercises the gated KWAIT_BLOCK list
 * traversal under both NTDDI_VERSION layouts.
 *
 *  - Pre-WIN8: every KWAIT_BLOCK carries a NextWaitBlock pointer; the
 *    last block links back to the first, forming a cycle. Iteration
 *    terminates when the chase pointer wraps to the head.
 *
 *  - WIN8+: KWAIT_BLOCK has no NextWaitBlock. Wait blocks live in a
 *    flat array on the thread (or supplied externally) and iteration
 *    is array-indexed via Thread->WaitBlockCount. The thread carries
 *    Thread->WaitBlockList as the array head.
 *
 * The kernel serializes all wait/satisfy through the dispatcher
 * database lock; we mirror that with a single file-scope mutex/condvar
 * that covers every KDISPATCHER_OBJECT — no per-object cond is needed
 * because every satisfy must wake every potential multi-waiter anyway.
 *
 * KEVENT/KSEMAPHORE in event.c remain pthread_cond-direct — they don't
 * exercise wait blocks. The wait-block stress harness (test_wait_stress)
 * uses KDISPATCHER_OBJECT exclusively so the gated traversal is on the
 * critical path of every assertion.
 */

#include <ntos_user.h>

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

/* DH_LIST_ENTRY helpers — keep parallel to the kernel's LIST_ENTRY
 * macros so the harness exercises the same insert/remove shape. */

static void
DhInitializeListHead(PDH_LIST_ENTRY Head)
{
    Head->Flink = Head;
    Head->Blink = Head;
}

static void
DhInsertTailList(PDH_LIST_ENTRY Head, PDH_LIST_ENTRY Entry)
{
    Entry->Flink = Head;
    Entry->Blink = Head->Blink;
    Head->Blink->Flink = Entry;
    Head->Blink = Entry;
}

static void
DhRemoveEntryList(PDH_LIST_ENTRY Entry)
{
    Entry->Blink->Flink = Entry->Flink;
    Entry->Flink->Blink = Entry->Blink;
    /* Poison so a double-link is caught — the next ASSERT below shows
     * up if we re-touch a removed entry. */
    Entry->Flink = NULL;
    Entry->Blink = NULL;
}

/* Single dispatcher-database-equivalent lock + condvar. The kernel uses
 * the global dispatcher database spinlock; we use a single mutex/cond
 * for the same purpose. */
static pthread_mutex_t g_DispLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_DispCond = PTHREAD_COND_INITIALIZER;

void
NTAPI
KeInitializeDispatcher(PKDISPATCHER_OBJECT Dispatcher,
                       UCHAR Type,
                       LONG SignalState)
{
    Dispatcher->Tag = KObjectTagDispatcher;
    pthread_mutex_init(&Dispatcher->Mutex, NULL);
    pthread_cond_init(&Dispatcher->Cond, NULL);
    Dispatcher->Header.Type = Type;
    Dispatcher->Header.Size = sizeof(*Dispatcher);
    Dispatcher->Header.SignalState = SignalState;
    DhInitializeListHead(&Dispatcher->Header.WaitListHead);
}

LONG
NTAPI
KeSatisfyDispatcher(PKDISPATCHER_OBJECT Dispatcher, LONG Adjustment)
{
    LONG Previous;

    pthread_mutex_lock(&g_DispLock);
    Previous = Dispatcher->Header.SignalState;
    Dispatcher->Header.SignalState += Adjustment;
    pthread_cond_broadcast(&g_DispCond);
    pthread_mutex_unlock(&g_DispLock);

    return Previous;
}

/* Walk-the-blocks helper: gated on the layout. The harness's expectation
 * is that the same caller body works under either NTDDI gate; the only
 * difference is *how* we step from one block to the next.
 *
 * The macros below are DELIBERATELY shaped like the kernel's KiUnlinkThread:
 * pre-WIN8 chases NextWaitBlock until it wraps; WIN8+ walks an array up
 * to WaitBlockCount. This is the load-bearing piece of the slice. */
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
#define WAIT_BLOCK_ITER_INIT(thread, count) \
    PKWAIT_BLOCK __WaitIterHead = (thread)->WaitBlockList; \
    PKWAIT_BLOCK __WaitIter = __WaitIterHead; \
    int __WaitIterFirst = 1; \
    (void)(count)
#define WAIT_BLOCK_ITER_DONE() \
    (!__WaitIterFirst && __WaitIter == __WaitIterHead)
#define WAIT_BLOCK_ITER_NEXT() \
    do { __WaitIter = __WaitIter->NextWaitBlock; __WaitIterFirst = 0; } while (0)
#define WAIT_BLOCK_ITER_CURRENT() (__WaitIter)
#else
#define WAIT_BLOCK_ITER_INIT(thread, count) \
    PKWAIT_BLOCK __WaitIterArr = (thread)->WaitBlockList; \
    UCHAR __WaitIterCount = (thread)->WaitBlockCount; \
    UCHAR __WaitIterIdx = 0; \
    (void)(count)
#define WAIT_BLOCK_ITER_DONE() (__WaitIterIdx >= __WaitIterCount)
#define WAIT_BLOCK_ITER_NEXT() do { __WaitIterIdx++; } while (0)
#define WAIT_BLOCK_ITER_CURRENT() (&__WaitIterArr[__WaitIterIdx])
#endif

static void
TimespecAddRelative100ns(struct timespec *Ts, LONGLONG Relative100ns)
{
    LONGLONG Ns = (-Relative100ns) * 100;

    Ts->tv_sec += Ns / 1000000000LL;
    Ts->tv_nsec += Ns % 1000000000LL;
    if (Ts->tv_nsec >= 1000000000L)
    {
        Ts->tv_sec++;
        Ts->tv_nsec -= 1000000000L;
    }
}

/* Wait on a single KDISPATCHER_OBJECT via the gated wait-block-list
 * traversal — uses Thread->WaitBlock[0] under WIN8+, a stack block
 * pre-WIN8 (which lacks the embedded array on this lean KTHREAD).
 *
 * Returns:
 *   STATUS_SUCCESS    on signal
 *   STATUS_UNSUCCESSFUL on timeout
 */
static NTSTATUS
WaitForSingleDispatcher(PKDISPATCHER_OBJECT Dispatcher, PLARGE_INTEGER Timeout)
{
    NTSTATUS Status = STATUS_SUCCESS;
    PKTHREAD Thread = KeGetCurrentThread();
    PKWAIT_BLOCK WaitBlock;
    int WaitResult = 0;

    if (!Thread)
        return STATUS_INVALID_PARAMETER;

#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    /* Pre-WIN8: stack-resident wait block; no embedded array on the
     * lean KTHREAD. Single-element cycle so the gated walk terminates. */
    KWAIT_BLOCK Block;
    memset(&Block, 0, sizeof(Block));
    WaitBlock = &Block;
    Thread->WaitBlockList = WaitBlock;
    WaitBlock->NextWaitBlock = WaitBlock;
#else
    /* WIN8+: use the embedded array entry and explicit count. */
    WaitBlock = &Thread->WaitBlock[0];
    memset(WaitBlock, 0, sizeof(*WaitBlock));
    Thread->WaitBlockList = WaitBlock;
    Thread->WaitBlockCount = 1;
#endif
    WaitBlock->Object = Dispatcher;
    WaitBlock->WaitKey = 0;
    WaitBlock->WaitType = WaitAny;
    WaitBlock->Thread = Thread;
    WaitBlock->BlockState = 0;

    pthread_mutex_lock(&g_DispLock);

    DhInsertTailList(&Dispatcher->Header.WaitListHead,
                     &WaitBlock->WaitListEntry);

    while (Dispatcher->Header.SignalState <= 0 && WaitResult == 0)
    {
        if (Timeout && Timeout->QuadPart < 0)
        {
            struct timespec Ts;

            clock_gettime(CLOCK_REALTIME, &Ts);
            TimespecAddRelative100ns(&Ts, Timeout->QuadPart);
            WaitResult = pthread_cond_timedwait(&g_DispCond, &g_DispLock, &Ts);
        }
        else
        {
            WaitResult = pthread_cond_wait(&g_DispCond, &g_DispLock);
        }
    }

    /* Walk the wait blocks via the gated traversal, removing each. The
     * loop body is identical to KeWaitForMultipleObjects's; the only
     * difference is the wait-block-list shape (cyclic vs counted). */
    {
        WAIT_BLOCK_ITER_INIT(Thread, 1);
        do
        {
            PKWAIT_BLOCK Iter = WAIT_BLOCK_ITER_CURRENT();

            /* Defensive: a doubly-removed block has NULL Flink (poison
             * from DhRemoveEntryList). If the iteration revisits the
             * same block, this catches it. */
            assert(Iter->WaitListEntry.Flink != NULL);
            DhRemoveEntryList(&Iter->WaitListEntry);
            WAIT_BLOCK_ITER_NEXT();
        } while (!WAIT_BLOCK_ITER_DONE());
    }

    if (WaitResult == ETIMEDOUT)
    {
        Status = STATUS_UNSUCCESSFUL;
    }
    else if (WaitResult != 0)
    {
        Status = STATUS_UNSUCCESSFUL;
    }
    else
    {
        if (Dispatcher->Header.Type == KDISPATCHER_TYPE_EVENT_SYNCH ||
            Dispatcher->Header.Type == KDISPATCHER_TYPE_SEMAPHORE)
        {
            assert(Dispatcher->Header.SignalState > 0);
            Dispatcher->Header.SignalState--;
        }
    }

    pthread_mutex_unlock(&g_DispLock);
    return Status;
}

/* Public KeWaitForMultipleObjects: WaitAny on an array of dispatcher
 * objects (KEVENT/KSEMAPHORE not supported here — they're separate
 * pthread_cond primitives by design).
 *
 * The gated traversal pattern is the load-bearing part: it is the
 * same shape that the kernel's KiUnlinkThread takes, and what would
 * crash if NextWaitBlock were referenced under WIN8+. The rest is
 * scaffolding to make the assertions meaningful.
 *
 * Return value: index of the satisfied object on success, or
 * STATUS_UNSUCCESSFUL on timeout.
 */
NTSTATUS
NTAPI
KeWaitForMultipleObjects(ULONG Count,
                         PVOID Object[],
                         UCHAR WaitType,
                         KWAIT_REASON WaitReason,
                         MODE WaitMode,
                         BOOLEAN Alertable,
                         PLARGE_INTEGER Timeout OPTIONAL,
                         PKWAIT_BLOCK WaitBlockArray OPTIONAL)
{
    NTSTATUS Status = STATUS_SUCCESS;
    PKTHREAD Thread = KeGetCurrentThread();
    PKDISPATCHER_OBJECT *Dispatchers = (PKDISPATCHER_OBJECT *)Object;
    ULONG Index;
    BOOLEAN Satisfied = FALSE;

    (void)WaitReason;
    (void)WaitMode;
    (void)Alertable;
    (void)WaitType;

    if (!Thread)
        return STATUS_INVALID_PARAMETER;
    if (Count == 0 || Count > MAXIMUM_WAIT_OBJECTS)
        return STATUS_INVALID_PARAMETER;

    if (!WaitBlockArray)
    {
#if (NTOS_USER_NTDDI_VERSION >= NTOS_USER_NTDDI_WIN8)
        if (Count > THREAD_WAIT_OBJECTS)
            return STATUS_INVALID_PARAMETER;
        WaitBlockArray = &Thread->WaitBlock[0];
#else
        return STATUS_INVALID_PARAMETER;
#endif
    }

    /* Setup wait blocks via the gated chain pattern. */
    for (Index = 0; Index < Count; Index++)
    {
        PKWAIT_BLOCK WaitBlock = &WaitBlockArray[Index];
        memset(WaitBlock, 0, sizeof(*WaitBlock));
        WaitBlock->Object = Dispatchers[Index];
        WaitBlock->WaitKey = (USHORT)Index;
        WaitBlock->WaitType = WaitAny;
        WaitBlock->Thread = Thread;
        WaitBlock->BlockState = 0;
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
        WaitBlock->NextWaitBlock = &WaitBlockArray[Index + 1];
#endif
    }
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    /* Close the cycle */
    WaitBlockArray[Count - 1].NextWaitBlock = WaitBlockArray;
#else
    Thread->WaitBlockCount = (UCHAR)Count;
#endif
    Thread->WaitBlockList = WaitBlockArray;

    pthread_mutex_lock(&g_DispLock);

    /* Insert each wait block into its dispatcher's wait list. */
    for (Index = 0; Index < Count; Index++)
    {
        PKDISPATCHER_OBJECT D = Dispatchers[Index];
        PKWAIT_BLOCK WaitBlock = &WaitBlockArray[Index];
        DhInsertTailList(&D->Header.WaitListHead,
                         &WaitBlock->WaitListEntry);
    }

    /* Recheck all SignalStates; if any is signaled, satisfy that one
     * (WaitAny semantics) and break. */
    while (!Satisfied)
    {
        ULONG WhichSignal = (ULONG)-1;

        for (Index = 0; Index < Count; Index++)
        {
            PKDISPATCHER_OBJECT D = Dispatchers[Index];
            if (D->Header.SignalState > 0)
            {
                WhichSignal = Index;
                break;
            }
        }

        if (WhichSignal != (ULONG)-1)
        {
            PKDISPATCHER_OBJECT D = Dispatchers[WhichSignal];

            if (D->Header.Type == KDISPATCHER_TYPE_EVENT_SYNCH ||
                D->Header.Type == KDISPATCHER_TYPE_SEMAPHORE)
            {
                D->Header.SignalState--;
            }

            Status = (NTSTATUS)WhichSignal;
            Satisfied = TRUE;
            break;
        }

        if (Timeout && Timeout->QuadPart < 0)
        {
            struct timespec Ts;
            int Wr;

            clock_gettime(CLOCK_REALTIME, &Ts);
            TimespecAddRelative100ns(&Ts, Timeout->QuadPart);
            Wr = pthread_cond_timedwait(&g_DispCond, &g_DispLock, &Ts);
            if (Wr == ETIMEDOUT)
            {
                Status = STATUS_UNSUCCESSFUL;
                break;
            }
        }
        else
        {
            pthread_cond_wait(&g_DispCond, &g_DispLock);
        }
    }

    /* Unlink ALL blocks via the gated traversal — load-bearing. */
    {
        WAIT_BLOCK_ITER_INIT(Thread, Count);
        do
        {
            PKWAIT_BLOCK Iter = WAIT_BLOCK_ITER_CURRENT();

            assert(Iter->WaitListEntry.Flink != NULL);
            DhRemoveEntryList(&Iter->WaitListEntry);
            WAIT_BLOCK_ITER_NEXT();
        } while (!WAIT_BLOCK_ITER_DONE());
    }

    pthread_mutex_unlock(&g_DispLock);
    return Status;
}

/* Internal entry the KEVENT-aware KeWaitForSingleObject in event.c
 * forwards to when the tag is KObjectTagDispatcher. Declared here
 * (extern visibility), called from event.c. */
NTSTATUS
NTAPI
KeWaitForSingleDispatcher_Internal(PKDISPATCHER_OBJECT Dispatcher,
                                   PLARGE_INTEGER Timeout)
{
    return WaitForSingleDispatcher(Dispatcher, Timeout);
}
