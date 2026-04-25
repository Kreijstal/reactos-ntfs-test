#include <ntos_user.h>

#include <string.h>

static __thread PKTHREAD CurrentThread;

void
NTAPI
KeRegisterCurrentThread(PKTHREAD Thread)
{
    memset(Thread, 0, sizeof(*Thread));
    KeInitializeSpinLock(&Thread->ThreadLock);
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    KeInitializeSpinLock(&Thread->ApcQueueLock);
#endif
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
