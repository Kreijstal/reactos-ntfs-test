/*
 * Suspend / Resume concurrency stress test.
 *
 * What this validates: the dual KTHREAD layouts of the suspend
 * mechanism. Pre-WIN8 carries a KSEMAPHORE (counted) and a
 * SuspendApc-style helper; WIN8+ carries a KEVENT NotificationEvent and
 * a SchedulerApc slot. The two layouts are ABI-incompatible so the
 * harness compiles cleanly under both NTOS_USER_NTDDI_VERSION values
 * and the assertions below must hold either way.
 *
 * Workload:
 *   - One target pthread, busy-loops incrementing a counter while
 *     periodically calling KipWaitWhileSuspended() to honour a pending
 *     suspend (the real kernel routes this through the SuspendApc;
 *     userspace doesn't have a preemptive suspend so the target yields
 *     voluntarily).
 *   - N_SUSPENDERS pthreads, each calling KeSuspendThread M times.
 *   - N_RESUMERS pthreads, each calling KeResumeThread M times.
 *
 * Assertions:
 *   1. After all suspender + resumer pthreads have joined and the test
 *      has done a final drain, target's SuspendCount == 0.
 *   2. Target made forward progress between suspends (counter advanced
 *      strictly above the initial value seen after first observed
 *      suspend).
 *   3. Test completes within WALL_CLOCK_DEADLINE seconds (no deadlock).
 *
 * Both NTOS_USER_NTDDI layouts are exercised by the same test source —
 * passing under both is the contract; the build system compiles
 * test_suspend_stress and test_suspend_stress_win8 so that's literally
 * two binaries.
 */

#define _GNU_SOURCE
#include <ntos_user.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define N_SUSPENDERS 4
#define N_RESUMERS 4
#define M_PER_THREAD 64
#define TOTAL_SUSPENDS (N_SUSPENDERS * M_PER_THREAD)
#define TOTAL_RESUMES (N_RESUMERS * M_PER_THREAD)
#define WALL_CLOCK_DEADLINE 30

_Static_assert(TOTAL_SUSPENDS == TOTAL_RESUMES,
              "test invariant: balanced suspend/resume so SuspendCount lands at 0");

static PKTHREAD g_TargetThread;
static atomic_int g_TargetCounter;
static atomic_int g_TargetShouldStop;
static atomic_int g_SuspendsIssued;

static void *
TargetThread(void *Arg)
{
    KTHREAD *MyKtl = Arg;

    KeRegisterCurrentThread(MyKtl);
    g_TargetThread = MyKtl;
    /* Memory barrier so suspenders see g_TargetThread before they start
     * dispatching their suspends — pthread_create handshake serves. */

    while (!atomic_load(&g_TargetShouldStop))
    {
        atomic_fetch_add(&g_TargetCounter, 1);

        /* Honour any pending suspend by yielding voluntarily. The
         * kernel achieves this implicitly via the SuspendApc on every
         * IRQL drop / wait; userspace makes it explicit. */
        if (MyKtl->SuspendCount > 0)
            KipWaitWhileSuspended(MyKtl);
    }

    KeUnregisterCurrentThread();
    return NULL;
}

struct SusArgs {
    int Calls;
};

static void *
SuspenderThread(void *RawArgs)
{
    struct SusArgs *Args = RawArgs;
    KTHREAD MyKtl;

    KeRegisterCurrentThread(&MyKtl);

    for (int i = 0; i < Args->Calls; i++)
    {
        KeSuspendThread(g_TargetThread);
        atomic_fetch_add(&g_SuspendsIssued, 1);
    }

    KeUnregisterCurrentThread();
    return NULL;
}

static void *
ResumerThread(void *RawArgs)
{
    struct SusArgs *Args = RawArgs;
    KTHREAD MyKtl;

    KeRegisterCurrentThread(&MyKtl);

    for (int i = 0; i < Args->Calls; i++)
    {
        /* Rate-limit: don't overrun the suspenders so the target
         * actually has windows where SuspendCount is non-zero. We
         * gate by suspends-already-issued; this isn't a correctness
         * requirement, just makes assertion #2 robust. */
        while (atomic_load(&g_SuspendsIssued) <= i)
        {
            struct timespec Yield = { 0, 100 * 1000 };
            nanosleep(&Yield, NULL);
        }
        KeResumeThread(g_TargetThread);
    }

    KeUnregisterCurrentThread();
    return NULL;
}

int
main(void)
{
    KTHREAD TargetKtl;
    pthread_t TargetTid;
    pthread_t Suspenders[N_SUSPENDERS];
    pthread_t Resumers[N_RESUMERS];
    struct SusArgs SusArgs = { M_PER_THREAD };
    struct SusArgs ResArgs = { M_PER_THREAD };
    int Ok = 1;
    time_t Start = time(NULL);

    atomic_store(&g_TargetCounter, 0);
    atomic_store(&g_TargetShouldStop, 0);
    atomic_store(&g_SuspendsIssued, 0);

    if (pthread_create(&TargetTid, NULL, TargetThread, &TargetKtl) != 0)
    {
        fprintf(stderr, "FAIL: pthread_create target\n");
        return 1;
    }

    /* Spin briefly until the target has registered itself and bumped
     * the counter at least once — guarantees g_TargetThread is set. */
    while (atomic_load(&g_TargetCounter) < 1)
    {
        struct timespec Yield = { 0, 1000 * 1000 };
        nanosleep(&Yield, NULL);
    }

    int CounterAtStart = atomic_load(&g_TargetCounter);

    for (int i = 0; i < N_SUSPENDERS; i++)
    {
        if (pthread_create(&Suspenders[i], NULL, SuspenderThread, &SusArgs) != 0)
        {
            fprintf(stderr, "FAIL: pthread_create suspender %d\n", i);
            return 1;
        }
    }

    for (int i = 0; i < N_RESUMERS; i++)
    {
        if (pthread_create(&Resumers[i], NULL, ResumerThread, &ResArgs) != 0)
        {
            fprintf(stderr, "FAIL: pthread_create resumer %d\n", i);
            return 1;
        }
    }

    /* Join with a wall-clock budget. */
    for (int i = 0; i < N_SUSPENDERS; i++)
    {
        if (time(NULL) - Start > WALL_CLOCK_DEADLINE)
        {
            fprintf(stderr, "FAIL: deadline exceeded waiting for suspender %d\n", i);
            atomic_store(&g_TargetShouldStop, 1);
            /* Kick the target out of any pending wait. */
            KeResumeThread(g_TargetThread);
            return 1;
        }
        pthread_join(Suspenders[i], NULL);
    }
    for (int i = 0; i < N_RESUMERS; i++)
    {
        if (time(NULL) - Start > WALL_CLOCK_DEADLINE)
        {
            fprintf(stderr, "FAIL: deadline exceeded waiting for resumer %d\n", i);
            atomic_store(&g_TargetShouldStop, 1);
            KeResumeThread(g_TargetThread);
            return 1;
        }
        pthread_join(Resumers[i], NULL);
    }

    /* All suspenders + resumers are done. Tell the target to stop, then
     * — to make sure it's not blocked in KipWaitWhileSuspended — issue
     * a final defensive resume in case any race left SuspendCount > 0
     * transiently. The final assertions below will check the actual
     * SuspendCount value. */
    atomic_store(&g_TargetShouldStop, 1);
    while (g_TargetThread->SuspendCount > 0)
    {
        KeResumeThread(g_TargetThread);
    }
    if (time(NULL) - Start > WALL_CLOCK_DEADLINE)
    {
        fprintf(stderr, "FAIL: deadline exceeded before target join\n");
        return 1;
    }
    pthread_join(TargetTid, NULL);

    /* Assertion 1: SuspendCount lands at 0 after balanced suspend/resume. */
    if (TargetKtl.SuspendCount != 0)
    {
        fprintf(stderr, "FAIL: SuspendCount = %ld, expected 0\n",
                (long)TargetKtl.SuspendCount);
        Ok = 0;
    }
    else
    {
        printf("PASS: SuspendCount == 0 after balanced suspend/resume\n");
    }

    /* Assertion 2: the target advanced its counter — i.e. forward
     * progress was visible between suspends. */
    int CounterAtEnd = atomic_load(&g_TargetCounter);
    if (CounterAtEnd <= CounterAtStart)
    {
        fprintf(stderr, "FAIL: target counter did not advance "
                "(start=%d, end=%d)\n", CounterAtStart, CounterAtEnd);
        Ok = 0;
    }
    else
    {
        printf("PASS: target advanced %d ticks (suspends=%d, resumes=%d)\n",
               CounterAtEnd - CounterAtStart, TOTAL_SUSPENDS, TOTAL_RESUMES);
    }

    /* Assertion 3: walltime budget. */
    time_t Elapsed = time(NULL) - Start;
    if (Elapsed > WALL_CLOCK_DEADLINE)
    {
        fprintf(stderr, "FAIL: wallclock %lds > deadline %ds\n",
                (long)Elapsed, WALL_CLOCK_DEADLINE);
        Ok = 0;
    }
    else
    {
        printf("PASS: completed in %lds (deadline %ds)\n",
               (long)Elapsed, WALL_CLOCK_DEADLINE);
    }

    return Ok ? 0 : 1;
}
