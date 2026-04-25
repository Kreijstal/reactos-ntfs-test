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

NTSTATUS
NTAPI
KeWaitForSingleObject(PVOID Object,
                      KWAIT_REASON WaitReason,
                      MODE WaitMode,
                      BOOLEAN Alertable,
                      PLARGE_INTEGER Timeout OPTIONAL)
{
    PKEVENT Event = Object;
    NTSTATUS Status = STATUS_SUCCESS;
    int WaitResult = 0;

    (void)WaitReason;
    (void)WaitMode;
    (void)Alertable;

    if (!Event)
        return STATUS_INVALID_PARAMETER;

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
