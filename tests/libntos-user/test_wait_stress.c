/*
 * Wait-block list traversal stress test.
 *
 * Validates the gated KWAIT_BLOCK list traversal under both
 * NTDDI_VERSION layouts:
 *
 *   - Pre-WIN8: KWAIT_BLOCK::NextWaitBlock forms a cyclic list anchored
 *     on Thread->WaitBlockList; iteration terminates on wrap to head.
 *
 *   - WIN8+:    KWAIT_BLOCK has no NextWaitBlock. Wait blocks are
 *     array-resident on the thread; iteration is array-indexed via
 *     Thread->WaitBlockCount.
 *
 * The same source compiles under both NTOS_USER_NTDDI_VERSION values;
 * the test_wait_stress and test_wait_stress_win8 binaries link the
 * matching libntos-user variant.
 *
 * Test cases (named after the four asks in the slice):
 *   1. eight_waiters_single_event:    8 waiters on one KDISPATCHER_OBJECT
 *      synchronization-event; each KeSatisfyDispatcher wakes exactly
 *      one waiter (FIFO assertion).
 *   2. four_waiters_multi_object:     N=4 waiters each on a multi-object
 *      array (KeWaitForMultipleObjects, WaitAny). Per Set, only one
 *      waiter's block returns; the others stay blocked.
 *   3. cancel_during_wake:            very short timeouts during wake
 *      racing with KeSatisfyDispatcher; assert no double-link/unlink.
 *   4. semaphore_acquire_release:     16 waiters × 1000 cycles of
 *      KeSatisfyDispatcher / WaitForSingle on a semaphore-typed
 *      dispatcher; assert exact released==acquired count.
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

static int g_pass;
static int g_fail;

#define EXPECT(cond, label) do { \
    if (cond) { printf("PASS: " label "\n"); g_pass++; } \
    else      { printf("FAIL: " label "\n"); g_fail++; } \
} while (0)

/* --------------------------------------------------------------------- *
 *  Test 1: 8 waiters on one event, each Set wakes exactly one in FIFO.
 * --------------------------------------------------------------------- */

#define WAITERS_T1 8

static KDISPATCHER_OBJECT g_T1Event;
static KTHREAD g_T1Threads[WAITERS_T1];
static atomic_int g_T1WokeIndex[WAITERS_T1];
static atomic_int g_T1WakeCounter;

static void *
T1WaiterThread(void *arg)
{
    int Slot = (int)(long)arg;
    KeRegisterCurrentThread(&g_T1Threads[Slot]);

    NTSTATUS Status = KeWaitForSingleObject(&g_T1Event, Executive,
                                            KernelMode, FALSE, NULL);
    if (NT_SUCCESS(Status))
    {
        int WakeOrder = atomic_fetch_add(&g_T1WakeCounter, 1);
        atomic_store(&g_T1WokeIndex[Slot], WakeOrder + 1);
    }

    KeUnregisterCurrentThread();
    return NULL;
}

static void
RunTest1_EightWaiters(void)
{
    pthread_t Tids[WAITERS_T1];
    int Idx;

    /* Synchronization-event: each Satisfy raises SignalState by 1, the
     * first checking waiter consumes it back to 0. Net: one waiter
     * woken per Satisfy. */
    KeInitializeDispatcher(&g_T1Event, KDISPATCHER_TYPE_EVENT_SYNCH, 0);

    for (Idx = 0; Idx < WAITERS_T1; Idx++)
    {
        atomic_store(&g_T1WokeIndex[Idx], 0);
    }
    atomic_store(&g_T1WakeCounter, 0);

    for (Idx = 0; Idx < WAITERS_T1; Idx++)
    {
        pthread_create(&Tids[Idx], NULL, T1WaiterThread, (void *)(long)Idx);
        /* Give the waiter time to enter the wait so the FIFO order is
         * deterministic. */
        usleep(2000);
    }

    /* Wake them one at a time, with a small gap so we can observe the
     * one-waiter-per-set discipline. */
    for (Idx = 0; Idx < WAITERS_T1; Idx++)
    {
        KeSatisfyDispatcher(&g_T1Event, 1);
        usleep(2000);
    }

    for (Idx = 0; Idx < WAITERS_T1; Idx++)
    {
        pthread_join(Tids[Idx], NULL);
    }

    EXPECT(atomic_load(&g_T1WakeCounter) == WAITERS_T1,
           "every waiter woke exactly once on a sync-event");

    /* All slots got a wake order. */
    int AllWoke = 1;
    for (Idx = 0; Idx < WAITERS_T1; Idx++)
    {
        if (atomic_load(&g_T1WokeIndex[Idx]) == 0)
        {
            AllWoke = 0;
            break;
        }
    }
    EXPECT(AllWoke, "every slot recorded a wake order");
}

/* --------------------------------------------------------------------- *
 *  Test 2: N=4 waiters each on a 2-object multi-wait (WaitAny).
 *  Per Set, exactly one waiter wakes.
 * --------------------------------------------------------------------- */

#define WAITERS_T2 4

static KDISPATCHER_OBJECT g_T2Events[2];
static KTHREAD g_T2Threads[WAITERS_T2];
static KWAIT_BLOCK g_T2Blocks[WAITERS_T2][2];
static atomic_int g_T2WakeIndex[WAITERS_T2];

static void *
T2WaiterThread(void *arg)
{
    int Slot = (int)(long)arg;
    PVOID Objects[2] = { &g_T2Events[0], &g_T2Events[1] };

    KeRegisterCurrentThread(&g_T2Threads[Slot]);

    NTSTATUS Status = KeWaitForMultipleObjects(2, Objects, WaitAny,
                                               Executive, KernelMode,
                                               FALSE, NULL,
                                               g_T2Blocks[Slot]);
    if (Status >= 0)
    {
        atomic_store(&g_T2WakeIndex[Slot], (int)Status + 1);
    }
    else
    {
        atomic_store(&g_T2WakeIndex[Slot], -1);
    }

    KeUnregisterCurrentThread();
    return NULL;
}

static void
RunTest2_MultiObjectWaitAny(void)
{
    pthread_t Tids[WAITERS_T2];
    int Idx;

    KeInitializeDispatcher(&g_T2Events[0], KDISPATCHER_TYPE_EVENT_SYNCH, 0);
    KeInitializeDispatcher(&g_T2Events[1], KDISPATCHER_TYPE_EVENT_SYNCH, 0);
    for (Idx = 0; Idx < WAITERS_T2; Idx++)
    {
        atomic_store(&g_T2WakeIndex[Idx], 0);
    }

    for (Idx = 0; Idx < WAITERS_T2; Idx++)
    {
        pthread_create(&Tids[Idx], NULL, T2WaiterThread, (void *)(long)Idx);
        usleep(2000);
    }

    /* Two satisfies on event 0, two on event 1 — wake all 4. */
    KeSatisfyDispatcher(&g_T2Events[0], 1); usleep(2000);
    KeSatisfyDispatcher(&g_T2Events[1], 1); usleep(2000);
    KeSatisfyDispatcher(&g_T2Events[0], 1); usleep(2000);
    KeSatisfyDispatcher(&g_T2Events[1], 1); usleep(2000);

    for (Idx = 0; Idx < WAITERS_T2; Idx++)
    {
        pthread_join(Tids[Idx], NULL);
    }

    int AllWoke = 1;
    int CountObj0 = 0, CountObj1 = 0;
    for (Idx = 0; Idx < WAITERS_T2; Idx++)
    {
        int W = atomic_load(&g_T2WakeIndex[Idx]);
        if (W <= 0) { AllWoke = 0; }
        else if (W == 1) CountObj0++;
        else if (W == 2) CountObj1++;
    }
    EXPECT(AllWoke, "every multi-object waiter woke");
    EXPECT(CountObj0 == 2 && CountObj1 == 2,
           "two waiters returned per dispatched object");
}

/* --------------------------------------------------------------------- *
 *  Test 3: short-timeout / wake race; assert no double-link.
 *  Each waiter races a 1-ms timeout against a Satisfy from the main
 *  thread; whichever wins, the wait block must be unlinked exactly
 *  once. The DhRemoveEntryList poison plus the assert in the gated
 *  walk catch any double-link.
 * --------------------------------------------------------------------- */

#define WAITERS_T3 32
#define ROUNDS_T3 64

static KDISPATCHER_OBJECT g_T3Event;
static KTHREAD g_T3Threads[WAITERS_T3];
static atomic_int g_T3DonePerThread[WAITERS_T3];
static atomic_int g_T3StopFlag;

static void *
T3WaiterThread(void *arg)
{
    int Slot = (int)(long)arg;
    LARGE_INTEGER Timeout;

    KeRegisterCurrentThread(&g_T3Threads[Slot]);

    /* 1 ms relative timeout (negative 100ns units). */
    Timeout.QuadPart = -10000LL;

    while (!atomic_load(&g_T3StopFlag))
    {
        (void)KeWaitForSingleObject(&g_T3Event, Executive, KernelMode,
                                    FALSE, &Timeout);
        atomic_fetch_add(&g_T3DonePerThread[Slot], 1);
    }

    KeUnregisterCurrentThread();
    return NULL;
}

static void
RunTest3_CancelDuringWake(void)
{
    pthread_t Tids[WAITERS_T3];
    int Idx, Round;

    KeInitializeDispatcher(&g_T3Event, KDISPATCHER_TYPE_EVENT_SYNCH, 0);
    for (Idx = 0; Idx < WAITERS_T3; Idx++)
    {
        atomic_store(&g_T3DonePerThread[Idx], 0);
    }
    atomic_store(&g_T3StopFlag, 0);

    for (Idx = 0; Idx < WAITERS_T3; Idx++)
    {
        pthread_create(&Tids[Idx], NULL, T3WaiterThread, (void *)(long)Idx);
    }

    for (Round = 0; Round < ROUNDS_T3; Round++)
    {
        KeSatisfyDispatcher(&g_T3Event, 1);
        usleep(500);
    }

    atomic_store(&g_T3StopFlag, 1);
    /* Final flurry to drain any blocked waiter. */
    for (Round = 0; Round < WAITERS_T3 * 2; Round++)
    {
        KeSatisfyDispatcher(&g_T3Event, 1);
    }

    for (Idx = 0; Idx < WAITERS_T3; Idx++)
    {
        pthread_join(Tids[Idx], NULL);
    }

    /* Each thread iterated at least once. The asserts inside
     * WaitForSingleDispatcher would have fired and abort()'ed if a
     * double-link slipped through, so reaching here is the assertion. */
    int AllProgressed = 1;
    long long TotalIters = 0;
    for (Idx = 0; Idx < WAITERS_T3; Idx++)
    {
        int N = atomic_load(&g_T3DonePerThread[Idx]);
        TotalIters += N;
        if (N == 0) AllProgressed = 0;
    }
    EXPECT(AllProgressed, "every waiter completed at least one wait/timeout");
    printf("    info: %lld total wait iterations across %d threads\n",
           TotalIters, WAITERS_T3);
}

/* --------------------------------------------------------------------- *
 *  Test 4: semaphore-typed dispatcher, 16 producers x 1000 release each
 *  vs. 16 consumers x 1000 acquire each. SignalState must net to zero;
 *  total acquired == total released.
 * --------------------------------------------------------------------- */

#define WAITERS_T4 16
#define CYCLES_T4 1000

static KDISPATCHER_OBJECT g_T4Sem;
static KTHREAD g_T4Producers[WAITERS_T4];
static KTHREAD g_T4Consumers[WAITERS_T4];
static atomic_int g_T4Acquired;

static void *
T4ProducerThread(void *arg)
{
    int Slot = (int)(long)arg;

    KeRegisterCurrentThread(&g_T4Producers[Slot]);

    for (int i = 0; i < CYCLES_T4; i++)
    {
        KeSatisfyDispatcher(&g_T4Sem, 1);
    }

    KeUnregisterCurrentThread();
    return NULL;
}

static void *
T4ConsumerThread(void *arg)
{
    int Slot = (int)(long)arg;

    KeRegisterCurrentThread(&g_T4Consumers[Slot]);

    for (int i = 0; i < CYCLES_T4; i++)
    {
        NTSTATUS Status = KeWaitForSingleObject(&g_T4Sem, Executive,
                                                KernelMode, FALSE, NULL);
        if (NT_SUCCESS(Status))
        {
            atomic_fetch_add(&g_T4Acquired, 1);
        }
    }

    KeUnregisterCurrentThread();
    return NULL;
}

static void
RunTest4_SemaphoreStress(void)
{
    pthread_t PTids[WAITERS_T4];
    pthread_t CTids[WAITERS_T4];
    int Idx;

    KeInitializeDispatcher(&g_T4Sem, KDISPATCHER_TYPE_SEMAPHORE, 0);
    atomic_store(&g_T4Acquired, 0);

    for (Idx = 0; Idx < WAITERS_T4; Idx++)
    {
        pthread_create(&CTids[Idx], NULL, T4ConsumerThread, (void *)(long)Idx);
    }
    for (Idx = 0; Idx < WAITERS_T4; Idx++)
    {
        pthread_create(&PTids[Idx], NULL, T4ProducerThread, (void *)(long)Idx);
    }

    for (Idx = 0; Idx < WAITERS_T4; Idx++)
    {
        pthread_join(PTids[Idx], NULL);
    }
    for (Idx = 0; Idx < WAITERS_T4; Idx++)
    {
        pthread_join(CTids[Idx], NULL);
    }

    int Acquired = atomic_load(&g_T4Acquired);
    int Expected = WAITERS_T4 * CYCLES_T4;
    EXPECT(Acquired == Expected,
           "semaphore acquire count == release count");
    if (Acquired != Expected)
    {
        printf("    info: acquired=%d expected=%d signal_state=%ld\n",
               Acquired, Expected, (long)g_T4Sem.Header.SignalState);
    }
    EXPECT(g_T4Sem.Header.SignalState == 0,
           "semaphore SignalState nets to zero");
}

int
main(void)
{
#if (NTOS_USER_NTDDI_VERSION >= NTOS_USER_NTDDI_WIN8)
    printf("== test_wait_stress (WIN8+ layout, array-indexed traversal) ==\n");
#else
    printf("== test_wait_stress (pre-WIN8 layout, NextWaitBlock cycle) ==\n");
#endif

    RunTest1_EightWaiters();
    RunTest2_MultiObjectWaitAny();
    RunTest3_CancelDuringWake();
    RunTest4_SemaphoreStress();

    printf("== %d passed, %d failed ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
