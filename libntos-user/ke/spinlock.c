#include <ntos_user.h>

void
NTAPI
KeInitializeSpinLock(PKSPIN_LOCK SpinLock)
{
    pthread_mutex_init(SpinLock, NULL);
}

void
NTAPI
KeAcquireInStackQueuedSpinLock(PKSPIN_LOCK SpinLock,
                               PKLOCK_QUEUE_HANDLE Handle)
{
    Handle->Lock = SpinLock;
    KeRaiseIrql(DISPATCH_LEVEL, &Handle->OldIrql);
    pthread_mutex_lock(SpinLock);
}

void
NTAPI
KeAcquireInStackQueuedSpinLockRaiseToSynch(PKSPIN_LOCK SpinLock,
                                           PKLOCK_QUEUE_HANDLE Handle)
{
    Handle->Lock = SpinLock;
    KeRaiseIrql(SYNCH_LEVEL, &Handle->OldIrql);
    pthread_mutex_lock(SpinLock);
}

/* AtDpcLevel: caller is already at DISPATCH_LEVEL or above, so don't raise.
 * Stash the current IRQL anyway so the matching release lowers correctly
 * (the kernel does the same: OldIrql = current IRQL). */
void
NTAPI
KeAcquireInStackQueuedSpinLockAtDpcLevel(PKSPIN_LOCK SpinLock,
                                         PKLOCK_QUEUE_HANDLE Handle)
{
    Handle->Lock = SpinLock;
    Handle->OldIrql = KeGetCurrentIrql();
    pthread_mutex_lock(SpinLock);
}

void
NTAPI
KeReleaseInStackQueuedSpinLock(PKLOCK_QUEUE_HANDLE Handle)
{
    pthread_mutex_unlock(Handle->Lock);
    KeLowerIrql(Handle->OldIrql);
}
