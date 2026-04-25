#include <ntos_user.h>

#include <stddef.h>

/*
 * Single chokepoint that picks the right per-thread lock for APC-queue
 * mutation. This is the inline-equivalent of ke_x.h's KiAcquireApcLock*
 * — keeping it in one helper here means phase D's port of the kernel
 * macros has exactly one caller to validate, and each NTDDI layout
 * gets exercised by the same harness without duplicating the
 * insert/drain logic.
 */
static void
KipAcquireApcLockRaiseToSynch(PKTHREAD Thread, PKLOCK_QUEUE_HANDLE Handle)
{
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    KeAcquireInStackQueuedSpinLockRaiseToSynch(&Thread->ApcQueueLock, Handle);
#else
    KeAcquireInStackQueuedSpinLockRaiseToSynch(&Thread->ThreadLock, Handle);
#endif
}

static void
KipReleaseApcLock(PKLOCK_QUEUE_HANDLE Handle)
{
    KeReleaseInStackQueuedSpinLock(Handle);
}

void
NTAPI
KeInitializeApc(PKAPC Apc,
                PKTHREAD Thread,
                KAPC_ENVIRONMENT Environment,
                PKKERNEL_ROUTINE KernelRoutine,
                PKRUNDOWN_ROUTINE RundownRoutine,
                PKNORMAL_ROUTINE NormalRoutine,
                KPROCESSOR_MODE ApcMode,
                void *NormalContext)
{
    Apc->Next = NULL;
    Apc->Thread = Thread;
    Apc->ApcStateIndex = Environment;
    Apc->ApcMode = ApcMode;
    Apc->Inserted = FALSE;
    Apc->KernelRoutine = KernelRoutine;
    Apc->RundownRoutine = RundownRoutine;
    Apc->NormalRoutine = NormalRoutine;
    Apc->NormalContext = NormalContext;
    Apc->SystemArgument1 = NULL;
    Apc->SystemArgument2 = NULL;
}

BOOLEAN
NTAPI
KeInsertQueueApc(PKAPC Apc,
                 void *SystemArgument1,
                 void *SystemArgument2,
                 KPROCESSOR_MODE Mode)
{
    KLOCK_QUEUE_HANDLE Handle;
    PKAPC *ListHead;
    PKAPC *Tail;

    (void)Mode; /* Mode-on-insert affects priority boost in real kernel; the
                 * harness slots APCs straight onto the queue head pointer
                 * indexed by Apc->ApcMode (set at KeInitializeApc time). */

    KipAcquireApcLockRaiseToSynch(Apc->Thread, &Handle);

    if (Apc->Inserted)
    {
        KipReleaseApcLock(&Handle);
        return FALSE;
    }

    Apc->SystemArgument1 = SystemArgument1;
    Apc->SystemArgument2 = SystemArgument2;
    Apc->Inserted = TRUE;
    Apc->Next = NULL;

    /* Push to the tail of the per-mode list so delivery is FIFO. */
    ListHead = (PKAPC *)&Apc->Thread->ApcState.ApcListHead[Apc->ApcMode];
    Tail = ListHead;
    while (*Tail)
        Tail = &(*Tail)->Next;
    *Tail = Apc;

    if (Apc->ApcMode == KernelProcessorMode)
        Apc->Thread->ApcState.KernelApcPending = TRUE;
    else
        Apc->Thread->ApcState.UserApcPending = TRUE;

    KipReleaseApcLock(&Handle);
    return TRUE;
}

ULONG
NTAPI
KiDispatchPendingApc(KPROCESSOR_MODE Mode)
{
    PKTHREAD Thread = KeGetCurrentThread();
    PKAPC *ListHead;
    ULONG Delivered = 0;

    if (Thread == NULL)
        return 0;

    ListHead = (PKAPC *)&Thread->ApcState.ApcListHead[Mode];

    for (;;)
    {
        KLOCK_QUEUE_HANDLE Handle;
        PKAPC Apc;
        PKNORMAL_ROUTINE NormalRoutine;
        void *NormalContext;
        void *SystemArgument1;
        void *SystemArgument2;

        KipAcquireApcLockRaiseToSynch(Thread, &Handle);
        Apc = *ListHead;
        if (Apc == NULL)
        {
            if (Mode == KernelProcessorMode)
                Thread->ApcState.KernelApcPending = FALSE;
            else
                Thread->ApcState.UserApcPending = FALSE;
            KipReleaseApcLock(&Handle);
            break;
        }
        *ListHead = Apc->Next;
        Apc->Inserted = FALSE;
        NormalRoutine = Apc->NormalRoutine;
        NormalContext = Apc->NormalContext;
        SystemArgument1 = Apc->SystemArgument1;
        SystemArgument2 = Apc->SystemArgument2;
        Thread->ApcState.KernelApcInProgress = (Mode == KernelProcessorMode);

        /* Kernel routine runs while still under the APC lock per the
         * real kernel contract — it's allowed to mutate NormalRoutine /
         * NormalContext / SystemArgument* before the normal routine
         * runs. */
        if (Apc->KernelRoutine != NULL)
        {
            Apc->KernelRoutine(Apc,
                               (void **)&NormalRoutine,
                               &NormalContext,
                               &SystemArgument1,
                               &SystemArgument2);
        }

        KipReleaseApcLock(&Handle);

        /* Normal routine runs at PASSIVE_LEVEL with no locks held. */
        if (NormalRoutine != NULL)
        {
            NormalRoutine(NormalContext, SystemArgument1, SystemArgument2);
        }

        Thread->ApcState.KernelApcInProgress = FALSE;
        Thread->ApcsDelivered++;
        Delivered++;
    }

    return Delivered;
}
