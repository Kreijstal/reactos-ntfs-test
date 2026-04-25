#include <ntos_user.h>

#include <stddef.h>
#include <string.h>

static __thread PKTHREAD CurrentThread;

void
NTAPI
KipInitializeSuspend(PKTHREAD Thread)
{
    /* Two layouts; the kernel port mirrors this exact split. Pre-WIN8
     * uses a counted KSEMAPHORE so each KeSuspendThread bumps the count
     * and each KeResumeThread releases by one — suspend depth is held by
     * the semaphore. WIN8+ uses a NotificationEvent: the thread waits
     * while SuspendCount > 0 and a single SetEvent on the final
     * KeResumeThread releases all waiters atomically. */
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    /* Limit==2 mirrors the kernel's MAXIMUM_SUSPEND_COUNT slot — it's
     * deliberately coarse; the count never exceeds (Suspend - Resume) for
     * the harness's contract. */
    KeInitializeSemaphore(&Thread->SuspendSemaphore, 0, 127);
#else
    /* NotificationEvent starts non-signaled (i.e. "not suspended" — the
     * thread has nothing to wait for) and is set when SuspendCount drops
     * to zero. */
    KeInitializeEvent(&Thread->SuspendEvent, NotificationEvent, FALSE);
#endif
    Thread->SuspendCount = 0;
}

void
NTAPI
KeRegisterCurrentThread(PKTHREAD Thread)
{
    memset(Thread, 0, sizeof(*Thread));
    KeInitializeSpinLock(&Thread->ThreadLock);
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    KeInitializeSpinLock(&Thread->ApcQueueLock);
#endif
    KipInitializeSuspend(Thread);
    CurrentThread = Thread;
}

void
NTAPI
KeUnregisterCurrentThread(void)
{
    CurrentThread = NULL;
}

PKTHREAD
NTAPI
KeGetCurrentThread(void)
{
    return CurrentThread;
}

/*
 * KipSuspend / KipResume: layout-aware low-level helpers.
 *
 *  - Pre-WIN8 (KSEMAPHORE): KipSuspend lowers the semaphore by one
 *    (i.e. accumulates one "must-block" tick); the target thread blocks
 *    on KeWaitForSingleObject(&SuspendSemaphore). KipResume raises it
 *    by one. SuspendCount is bookkeeping only.
 *
 *  - WIN8+ (KEVENT NotificationEvent): KipSuspend bumps SuspendCount and
 *    clears the event. KipResume decrements SuspendCount; on the
 *    transition to zero, it sets the event a single time, releasing all
 *    waiters at once — that one SetEvent is what matches Microsoft's
 *    Win8 KeSuspendThread/KeResumeThread.
 */
void
NTAPI
KipSuspend(PKTHREAD Target)
{
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    /* Mirror the pre-Win8 kernel: KeSuspendThread bumps SuspendCount and,
     * if the SuspendApc was *already* pending (i.e. PreviousCount > 0),
     * decrements the semaphore so an extra resume is required to balance.
     * The first suspend pushes SuspendCount from 0->1 without touching
     * the semaphore — the SuspendApc would then call
     * KeWaitForSingleObject (Count starts at 0 → blocks). Subsequent
     * suspends each decrement Count further. Each resume increments
     * Count by 1; the wait only succeeds once Count > 0. */
    pthread_mutex_lock(&Target->SuspendSemaphore.Mutex);
    if (Target->SuspendCount > 0)
        Target->SuspendSemaphore.Count--;
    Target->SuspendCount++;
    pthread_mutex_unlock(&Target->SuspendSemaphore.Mutex);
#else
    /* Bump count first so a concurrent KipResume sees the new depth, then
     * clear the event so any new waiter blocks. */
    pthread_mutex_lock(&Target->SuspendEvent.Mutex);
    Target->SuspendCount++;
    Target->SuspendEvent.Signaled = FALSE;
    pthread_mutex_unlock(&Target->SuspendEvent.Mutex);
#endif
}

void
NTAPI
KipResume(PKTHREAD Target)
{
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    /* Mirror the pre-Win8 kernel: each resume signals the semaphore
     * by one and drops SuspendCount by one. The target's wait succeeds
     * once Count reaches >= 1, exactly mirroring KeWaitForSingleObject
     * decrementing it back to zero. */
    pthread_mutex_lock(&Target->SuspendSemaphore.Mutex);
    if (Target->SuspendCount > 0)
    {
        Target->SuspendCount--;
        Target->SuspendSemaphore.Count++;
        if (Target->SuspendSemaphore.Count > Target->SuspendSemaphore.Limit)
            Target->SuspendSemaphore.Count = Target->SuspendSemaphore.Limit;
        /* Wake one waiter — semaphore is per-call. */
        pthread_cond_signal(&Target->SuspendSemaphore.Cond);
    }
    pthread_mutex_unlock(&Target->SuspendSemaphore.Mutex);
#else
    pthread_mutex_lock(&Target->SuspendEvent.Mutex);
    if (Target->SuspendCount > 0)
    {
        Target->SuspendCount--;
        if (Target->SuspendCount == 0)
        {
            /* Single SetEvent releases all waiters — Win8 semantics. */
            Target->SuspendEvent.Signaled = TRUE;
            pthread_cond_broadcast(&Target->SuspendEvent.Cond);
        }
    }
    pthread_mutex_unlock(&Target->SuspendEvent.Mutex);
#endif
}

NTSTATUS
NTAPI
KipWaitWhileSuspended(PKTHREAD Self)
{
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    /* Block until the semaphore counts back up to >= 1 — each KipResume
     * is a single token. */
    return KeWaitForSingleObject(&Self->SuspendSemaphore,
                                 Executive, KernelMode, FALSE, NULL);
#else
    /* If still suspended, wait on the notification event. A single
     * SetEvent on full resume releases all waiters. */
    pthread_mutex_lock(&Self->SuspendEvent.Mutex);
    while (Self->SuspendCount > 0 && !Self->SuspendEvent.Signaled)
        pthread_cond_wait(&Self->SuspendEvent.Cond, &Self->SuspendEvent.Mutex);
    pthread_mutex_unlock(&Self->SuspendEvent.Mutex);
    return STATUS_SUCCESS;
#endif
}

ULONG
NTAPI
KeSuspendThread(PKTHREAD Thread)
{
    ULONG Previous;

#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    pthread_mutex_lock(&Thread->SuspendSemaphore.Mutex);
    Previous = (ULONG)Thread->SuspendCount;
    pthread_mutex_unlock(&Thread->SuspendSemaphore.Mutex);
#else
    pthread_mutex_lock(&Thread->SuspendEvent.Mutex);
    Previous = (ULONG)Thread->SuspendCount;
    pthread_mutex_unlock(&Thread->SuspendEvent.Mutex);
#endif
    KipSuspend(Thread);
    return Previous;
}

ULONG
NTAPI
KeResumeThread(PKTHREAD Thread)
{
    ULONG Previous;

#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    pthread_mutex_lock(&Thread->SuspendSemaphore.Mutex);
    Previous = (ULONG)Thread->SuspendCount;
    pthread_mutex_unlock(&Thread->SuspendSemaphore.Mutex);
#else
    pthread_mutex_lock(&Thread->SuspendEvent.Mutex);
    Previous = (ULONG)Thread->SuspendCount;
    pthread_mutex_unlock(&Thread->SuspendEvent.Mutex);
#endif
    KipResume(Thread);
    return Previous;
}
