#include <ntos_user.h>

#include <errno.h>
#include <time.h>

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

void
NTAPI
KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State)
{
    Event->Tag = KObjectTagEvent;
    pthread_mutex_init(&Event->Mutex, NULL);
    pthread_cond_init(&Event->Cond, NULL);
    Event->Type = Type;
    Event->Signaled = State ? TRUE : FALSE;
}

LONG
NTAPI
KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait)
{
    LONG PreviousState;

    (void)Increment;
    (void)Wait;

    pthread_mutex_lock(&Event->Mutex);
    PreviousState = Event->Signaled;
    Event->Signaled = TRUE;
    if (Event->Type == NotificationEvent)
        pthread_cond_broadcast(&Event->Cond);
    else
        pthread_cond_signal(&Event->Cond);
    pthread_mutex_unlock(&Event->Mutex);

    return PreviousState;
}

void
NTAPI
KeClearEvent(PKEVENT Event)
{
    pthread_mutex_lock(&Event->Mutex);
    Event->Signaled = FALSE;
    pthread_mutex_unlock(&Event->Mutex);
}

LONG
NTAPI
KeResetEvent(PKEVENT Event)
{
    LONG PreviousState;

    pthread_mutex_lock(&Event->Mutex);
    PreviousState = Event->Signaled;
    Event->Signaled = FALSE;
    pthread_mutex_unlock(&Event->Mutex);

    return PreviousState;
}

void
NTAPI
KeInitializeSemaphore(PKSEMAPHORE Semaphore, LONG Count, LONG Limit)
{
    Semaphore->Tag = KObjectTagSemaphore;
    pthread_mutex_init(&Semaphore->Mutex, NULL);
    pthread_cond_init(&Semaphore->Cond, NULL);
    Semaphore->Count = Count;
    Semaphore->Limit = Limit;
}

LONG
NTAPI
KeReleaseSemaphore(PKSEMAPHORE Semaphore,
                   LONG Increment,
                   LONG Adjustment,
                   BOOLEAN Wait)
{
    LONG PreviousCount;

    (void)Increment;
    (void)Wait;

    pthread_mutex_lock(&Semaphore->Mutex);
    PreviousCount = Semaphore->Count;
    Semaphore->Count += Adjustment;
    /* Cap at Limit, matching the kernel's STATUS_SEMAPHORE_LIMIT_EXCEEDED
     * contract — we elide raising the status here (harness-only) but we
     * preserve the cap so wait counts stay bounded. */
    if (Semaphore->Count > Semaphore->Limit)
        Semaphore->Count = Semaphore->Limit;
    /* Wake every waiter; each will recheck Count > 0 under the lock and
     * decrement, so per-call decrement semantics are preserved. */
    pthread_cond_broadcast(&Semaphore->Cond);
    pthread_mutex_unlock(&Semaphore->Mutex);

    return PreviousCount;
}

static NTSTATUS
WaitForEvent(PKEVENT Event, PLARGE_INTEGER Timeout)
{
    NTSTATUS Status = STATUS_SUCCESS;
    int WaitResult = 0;

    pthread_mutex_lock(&Event->Mutex);
    while (!Event->Signaled && WaitResult == 0)
    {
        if (Timeout && Timeout->QuadPart < 0)
        {
            struct timespec Ts;

            clock_gettime(CLOCK_REALTIME, &Ts);
            TimespecAddRelative100ns(&Ts, Timeout->QuadPart);
            WaitResult = pthread_cond_timedwait(&Event->Cond, &Event->Mutex, &Ts);
        }
        else
        {
            WaitResult = pthread_cond_wait(&Event->Cond, &Event->Mutex);
        }
    }

    if (WaitResult == ETIMEDOUT)
        Status = STATUS_UNSUCCESSFUL;
    else if (WaitResult != 0)
        Status = STATUS_UNSUCCESSFUL;
    else if (Event->Type == SynchronizationEvent)
        Event->Signaled = FALSE;

    pthread_mutex_unlock(&Event->Mutex);
    return Status;
}

static NTSTATUS
WaitForSemaphore(PKSEMAPHORE Semaphore, PLARGE_INTEGER Timeout)
{
    NTSTATUS Status = STATUS_SUCCESS;
    int WaitResult = 0;

    pthread_mutex_lock(&Semaphore->Mutex);
    while (Semaphore->Count <= 0 && WaitResult == 0)
    {
        if (Timeout && Timeout->QuadPart < 0)
        {
            struct timespec Ts;

            clock_gettime(CLOCK_REALTIME, &Ts);
            TimespecAddRelative100ns(&Ts, Timeout->QuadPart);
            WaitResult = pthread_cond_timedwait(&Semaphore->Cond,
                                                &Semaphore->Mutex, &Ts);
        }
        else
        {
            WaitResult = pthread_cond_wait(&Semaphore->Cond, &Semaphore->Mutex);
        }
    }

    if (WaitResult == ETIMEDOUT)
        Status = STATUS_UNSUCCESSFUL;
    else if (WaitResult != 0)
        Status = STATUS_UNSUCCESSFUL;
    else
        Semaphore->Count--;

    pthread_mutex_unlock(&Semaphore->Mutex);
    return Status;
}

/* Forwarder into wait.c's gated KWAIT_BLOCK-list traversal path; only
 * KDISPATCHER_OBJECT routes through here. KEVENT/KSEMAPHORE remain on
 * the simpler pthread_cond paths above. */
extern NTSTATUS NTAPI KeWaitForSingleDispatcher_Internal(PKDISPATCHER_OBJECT,
                                                         PLARGE_INTEGER);

NTSTATUS
NTAPI
KeWaitForSingleObject(PVOID Object,
                      KWAIT_REASON WaitReason,
                      MODE WaitMode,
                      BOOLEAN Alertable,
                      PLARGE_INTEGER Timeout OPTIONAL)
{
    KOBJECT_TAG Tag;

    (void)WaitReason;
    (void)WaitMode;
    (void)Alertable;

    if (!Object)
        return STATUS_INVALID_PARAMETER;

    /* All three primitives carry KOBJECT_TAG as the first field;
     * dispatch on it to pick the right backend (the real kernel routes
     * via DISPATCHER_HEADER::Type). */
    Tag = *(KOBJECT_TAG *)Object;

    if (Tag == KObjectTagSemaphore)
        return WaitForSemaphore((PKSEMAPHORE)Object, Timeout);
    if (Tag == KObjectTagDispatcher)
        return KeWaitForSingleDispatcher_Internal((PKDISPATCHER_OBJECT)Object,
                                                  Timeout);

    return WaitForEvent((PKEVENT)Object, Timeout);
}
