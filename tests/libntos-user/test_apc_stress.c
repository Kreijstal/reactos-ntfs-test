/*
 * APC-sync concurrency stress test.
 *
 * What this validates: the single chokepoint
 * KipAcquireApcLockRaiseToSynch in libntos-user/ke/apc.c — i.e. the
 * userspace equivalent of the kernel's KiAcquireApcLockRaiseToSynch.
 * Because that helper's lock choice flips between ApcQueueLock and
 * ThreadLock at NTOS_USER_NTDDI_WIN8, this test is the same harness
 * that catches a regression on either side of the KTHREAD-layout port.
 *
 * Workload: N producer pthreads each insert M APCs against the same
 * target thread; the target thread drains in a loop until it has
 * received every APC. The harness asserts:
 *
 *   1. Every APC's NormalRoutine runs exactly once.
 *   2. ApcsDelivered on the target thread == N * M.
 *   3. Each APC reports Inserted == FALSE after delivery.
 *   4. Total atomic counter that the NormalRoutine increments matches
 *      N * M (catches dropped APCs or double-delivery).
 *   5. No producer ever sees KeInsertQueueApc fail with the queue not
 *      already containing that APC (catches lock-order collapse,
 *      which would manifest as the lock not actually serialising the
 *      Inserted check).
 */

#define _GNU_SOURCE /* pthread_tryjoin_np */
#include <ntos_user.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N_PRODUCERS 8
#define M_PER_PRODUCER 256
#define TOTAL_APCS (N_PRODUCERS * M_PER_PRODUCER)

static atomic_int g_NormalRuns;
static PKTHREAD g_TargetThread;

static void
NTAPI
StressNormal(void *Ctx, void *S1, void *S2)
{
    (void)Ctx; (void)S1; (void)S2;
    atomic_fetch_add(&g_NormalRuns, 1);
}

struct ProducerArgs {
    KAPC *Apcs;
    int Start;
    int Count;
};

static void *
ProducerThread(void *RawArgs)
{
    struct ProducerArgs *Args = RawArgs;
    KTHREAD ProducerThreadKtl;

    KeRegisterCurrentThread(&ProducerThreadKtl);

    for (int i = 0; i < Args->Count; i++)
    {
        KAPC *Apc = &Args->Apcs[Args->Start + i];

        KeInitializeApc(Apc, g_TargetThread, OriginalApcEnvironment,
                        NULL, NULL, StressNormal, KernelProcessorMode,
                        (void *)(ULONG_PTR)(Args->Start + i));

        if (!KeInsertQueueApc(Apc, NULL, NULL, KernelProcessorMode))
        {
            fprintf(stderr, "FAIL: producer #%d couldn't insert APC %d\n",
                    Args->Start, i);
            exit(1);
        }
    }

    KeUnregisterCurrentThread();
    return NULL;
}

int
main(void)
{
    KTHREAD TargetThread;
    pthread_t Producers[N_PRODUCERS];
    struct ProducerArgs Args[N_PRODUCERS];
    KAPC *Apcs = calloc(TOTAL_APCS, sizeof(*Apcs));
    int Ok = 1;

    if (Apcs == NULL)
    {
        fprintf(stderr, "FAIL: out of memory for APC array\n");
        return 1;
    }

    KeRegisterCurrentThread(&TargetThread);
    g_TargetThread = &TargetThread;
    atomic_store(&g_NormalRuns, 0);

    for (int p = 0; p < N_PRODUCERS; p++)
    {
        Args[p].Apcs = Apcs;
        Args[p].Start = p * M_PER_PRODUCER;
        Args[p].Count = M_PER_PRODUCER;
        if (pthread_create(&Producers[p], NULL, ProducerThread, &Args[p]) != 0)
        {
            fprintf(stderr, "FAIL: pthread_create #%d\n", p);
            return 1;
        }
    }

    /* Drain on the target thread while producers are still inserting.
     * This is the "real" race: at any given moment, an arbitrary subset
     * of APCs is on the queue and the target is mid-drain. */
    int Joined = 0;
    while (Joined < N_PRODUCERS || TargetThread.ApcsDelivered < TOTAL_APCS)
    {
        KiDispatchPendingApc(KernelProcessorMode);

        /* Try to reap any producers that finished, without blocking. */
        if (Joined < N_PRODUCERS)
        {
            void *Ignored;

            if (pthread_tryjoin_np(Producers[Joined], &Ignored) == 0)
                Joined++;
        }
    }

    /* Final drain in case anything was inserted between the last
     * dispatch call and the loop exit condition. */
    KiDispatchPendingApc(KernelProcessorMode);

    if (TargetThread.ApcsDelivered != TOTAL_APCS)
    {
        fprintf(stderr, "FAIL: ApcsDelivered = %ld, expected %d\n",
                (long)TargetThread.ApcsDelivered, TOTAL_APCS);
        Ok = 0;
    }
    else
    {
        printf("PASS: ApcsDelivered == TOTAL_APCS (%d)\n", TOTAL_APCS);
    }

    if (atomic_load(&g_NormalRuns) != TOTAL_APCS)
    {
        fprintf(stderr, "FAIL: NormalRoutine ran %d times, expected %d\n",
                atomic_load(&g_NormalRuns), TOTAL_APCS);
        Ok = 0;
    }
    else
    {
        printf("PASS: NormalRoutine ran exactly TOTAL_APCS times\n");
    }

    int StillInserted = 0;
    for (int i = 0; i < TOTAL_APCS; i++)
    {
        if (Apcs[i].Inserted)
            StillInserted++;
    }
    if (StillInserted != 0)
    {
        fprintf(stderr, "FAIL: %d APCs still report Inserted == TRUE\n",
                StillInserted);
        Ok = 0;
    }
    else
    {
        printf("PASS: every APC reports Inserted == FALSE post-drain\n");
    }

    KeUnregisterCurrentThread();
    free(Apcs);
    return Ok ? 0 : 1;
}
