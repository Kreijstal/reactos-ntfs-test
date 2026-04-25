/*
 * User-mode callout (KipBeginCallback / KipReturnFromCallback) stress
 * test.
 *
 * What this validates: the WIN8 KTHREAD::CallbackStack <-> LegoData
 * union alias added to ndk/ketypes.h. The kernel-side fix (commit
 * 2a4efeaf82b) only got QEMU-boot validation; this is the userspace
 * mirror that pins the alias outside the kernel.
 *
 * Coverage:
 *
 *   1. Single push/pop. Thread->CallbackStack starts NULL, push F1,
 *      CallbackStack == &F1, pop, back to NULL.
 *
 *   2. LIFO discipline. Push F1, F2, F3 in order; out-of-order return
 *      (F2 while F3 is on top) is rejected with
 *      STATUS_NO_CALLBACK_ACTIVE; in-order pops succeed.
 *
 *   3. Magic / corrupted-frame detection. A frame whose Magic field is
 *      cleared after push must fail KipReturnFromCallback with
 *      STATUS_INVALID_PARAMETER (and not silently corrupt the
 *      thread's CallbackStack pointer).
 *
 *   4. WIN8 alias verification (gated). Write to Thread->CallbackStack
 *      and read back via Thread->LegoData; reverse direction; assert
 *      both pointers and storage offsets match. The static_assert in
 *      ntos_user.h pins this at compile time too — this is the runtime
 *      poke that confirms an actual store/load round-trips through
 *      the same byte.
 *
 *   5. Cross-thread isolation. N pthreads each do M nested-2 push/pop
 *      cycles concurrently; each thread maintains an independent
 *      CallbackStack chain (per-pthread KTHREAD via
 *      KeRegisterCurrentThread). The harness asserts every pthread
 *      sees its own frames at every quiescent point and never
 *      observes another thread's pointer.
 */

#define _GNU_SOURCE
#include <ntos_user.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N_THREADS 4
#define M_CYCLES 256

static int
Require(int Condition, const char *Message)
{
    if (!Condition)
    {
        fprintf(stderr, "FAIL: %s\n", Message);
        return 0;
    }

    printf("PASS: %s\n", Message);
    return 1;
}

/* Single push/pop. */
static int
TestSinglePushPop(void)
{
    KTHREAD Thread;
    KCALLOUT_FRAME F1;
    int Ok = 1;

    KeRegisterCurrentThread(&Thread);

    Ok &= Require(Thread.CallbackStack == NULL,
                  "fresh KTHREAD has CallbackStack == NULL");

    KipBeginCallback(&F1);
    Ok &= Require(Thread.CallbackStack == &F1,
                  "after KipBeginCallback, Thread->CallbackStack points at F1");
    Ok &= Require(F1.Magic == KCALLOUT_FRAME_MAGIC,
                  "KipBeginCallback stamps the magic on the frame");
    Ok &= Require(F1.CallbackStack == 0,
                  "F1.CallbackStack snapshot of prior CallbackStack == NULL");

    NTSTATUS Status = KipReturnFromCallback(&F1);
    Ok &= Require(Status == STATUS_SUCCESS,
                  "KipReturnFromCallback succeeds on the active frame");
    Ok &= Require(Thread.CallbackStack == NULL,
                  "after pop, Thread->CallbackStack is NULL again");

    KeUnregisterCurrentThread();
    return Ok;
}

/* LIFO discipline + nested push/pop. */
static int
TestLifoDiscipline(void)
{
    KTHREAD Thread;
    KCALLOUT_FRAME F1, F2, F3;
    int Ok = 1;

    KeRegisterCurrentThread(&Thread);

    KipBeginCallback(&F1);
    Ok &= Require(Thread.CallbackStack == &F1,
                  "LIFO: push F1, top == &F1");

    KipBeginCallback(&F2);
    Ok &= Require(Thread.CallbackStack == &F2,
                  "LIFO: push F2, top == &F2");
    Ok &= Require((PVOID)F2.CallbackStack == (PVOID)&F1,
                  "LIFO: F2 saved F1 as prior CallbackStack");

    KipBeginCallback(&F3);
    Ok &= Require(Thread.CallbackStack == &F3,
                  "LIFO: push F3, top == &F3");
    Ok &= Require((PVOID)F3.CallbackStack == (PVOID)&F2,
                  "LIFO: F3 saved F2 as prior CallbackStack");

    /* Out-of-order pop must fail. */
    NTSTATUS Status = KipReturnFromCallback(&F2);
    Ok &= Require(Status == STATUS_NO_CALLBACK_ACTIVE,
                  "LIFO: out-of-order ReturnFromCallback(F2) rejected with "
                  "STATUS_NO_CALLBACK_ACTIVE");
    Ok &= Require(Thread.CallbackStack == &F3,
                  "LIFO: failed pop did not perturb the chain top");

    /* In-order pops succeed. */
    Ok &= Require(KipReturnFromCallback(&F3) == STATUS_SUCCESS,
                  "LIFO: pop F3 succeeds");
    Ok &= Require(Thread.CallbackStack == &F2,
                  "LIFO: top is &F2 after popping F3");
    Ok &= Require(KipReturnFromCallback(&F2) == STATUS_SUCCESS,
                  "LIFO: pop F2 succeeds");
    Ok &= Require(Thread.CallbackStack == &F1,
                  "LIFO: top is &F1 after popping F2");
    Ok &= Require(KipReturnFromCallback(&F1) == STATUS_SUCCESS,
                  "LIFO: pop F1 succeeds");
    Ok &= Require(Thread.CallbackStack == NULL,
                  "LIFO: chain empty after popping F1");

    KeUnregisterCurrentThread();
    return Ok;
}

/* Corrupted-frame detection via Magic. */
static int
TestCorruptedFrame(void)
{
    KTHREAD Thread;
    KCALLOUT_FRAME F;
    int Ok = 1;

    KeRegisterCurrentThread(&Thread);

    KipBeginCallback(&F);
    Ok &= Require(F.Magic == KCALLOUT_FRAME_MAGIC,
                  "Magic: stamped after push");

    /* Corrupt the magic — simulate stack-overrun or hostile
     * fault-injection. The pop must reject it without altering the
     * thread's CallbackStack. */
    F.Magic = 0xDEADBEEF;

    NTSTATUS Status = KipReturnFromCallback(&F);
    Ok &= Require(Status == STATUS_INVALID_PARAMETER,
                  "Magic: corrupted frame rejected with "
                  "STATUS_INVALID_PARAMETER");
    Ok &= Require(Thread.CallbackStack == &F,
                  "Magic: failed pop did not corrupt CallbackStack");

    /* Restore magic so the frame can be popped cleanly for cleanup. */
    F.Magic = KCALLOUT_FRAME_MAGIC;
    Ok &= Require(KipReturnFromCallback(&F) == STATUS_SUCCESS,
                  "Magic: restored frame pops successfully");

    KeUnregisterCurrentThread();
    return Ok;
}

#if (NTOS_USER_NTDDI_VERSION >= NTOS_USER_NTDDI_WIN8)
/*
 * WIN8-only: explicit runtime check that CallbackStack and LegoData
 * map to the same machine offset within KTHREAD. The static_assert in
 * ntos_user.h gives compile-time confidence; this poke validates that
 * an actual store/load actually round-trips through the same byte
 * (catches hypothetical compiler-bug or attribute-induced layout
 * surprises that would slip past offsetof).
 */
static int
TestWin8Alias(void)
{
    KTHREAD Thread;
    void *Probe1 = (void *)(ULONG_PTR)0xABCDEF0011223344ULL;
    void *Probe2 = (void *)(ULONG_PTR)0x1122334455667788ULL;
    int Ok = 1;

    KeRegisterCurrentThread(&Thread);

    /* Address identity. The static_assert in ntos_user.h enforces this
     * at compile time; do it again at runtime so the failure surface
     * is the test, not a build error in unrelated code. */
    Ok &= Require((PVOID)&Thread.CallbackStack == (PVOID)&Thread.LegoData,
                  "WIN8 alias: &CallbackStack == &LegoData");
    Ok &= Require(__builtin_offsetof(KTHREAD, CallbackStack) ==
                  __builtin_offsetof(KTHREAD, LegoData),
                  "WIN8 alias: offsetof(CallbackStack) == offsetof(LegoData)");

    /* Direction A: write CallbackStack, read LegoData. */
    Thread.CallbackStack = Probe1;
    Ok &= Require(Thread.LegoData == Probe1,
                  "WIN8 alias: write-CallbackStack -> read-LegoData "
                  "round-trips the bytes");

    /* Direction B: write LegoData, read CallbackStack. */
    Thread.LegoData = Probe2;
    Ok &= Require(Thread.CallbackStack == Probe2,
                  "WIN8 alias: write-LegoData -> read-CallbackStack "
                  "round-trips the bytes");

    Thread.CallbackStack = NULL;

    KeUnregisterCurrentThread();
    return Ok;
}
#endif /* NTOS_USER_NTDDI_VERSION >= NTOS_USER_NTDDI_WIN8 */

/* Cross-thread isolation. N pthreads each do M nested-2 push/pop
 * cycles; the test asserts each pthread maintains its own
 * CallbackStack chain. */
struct WorkerArgs {
    int ThreadId;
    int Cycles;
    /* Stamped on every successful pop so the main thread can verify
     * forward progress. Atomic because main reads them post-join, but
     * also because nothing in C says we can read a non-atomic int
     * written by a now-joined pthread without a barrier. */
    atomic_int CompletedCycles;
    /* Set non-zero if the worker observes any inconsistency. */
    atomic_int Faulted;
};

static atomic_int g_TotalCycles;
static atomic_int g_TotalPushes;
static atomic_int g_TotalPops;

static void *
WorkerThread(void *RawArgs)
{
    struct WorkerArgs *Args = RawArgs;
    KTHREAD MyThread;
    KCALLOUT_FRAME Outer, Inner;

    KeRegisterCurrentThread(&MyThread);

    /* Sanity at start. */
    if (MyThread.CallbackStack != NULL)
    {
        atomic_store(&Args->Faulted, 1);
        KeUnregisterCurrentThread();
        return NULL;
    }

    for (int i = 0; i < Args->Cycles; i++)
    {
        KipBeginCallback(&Outer);
        atomic_fetch_add(&g_TotalPushes, 1);
        if (MyThread.CallbackStack != &Outer)
        {
            atomic_store(&Args->Faulted, 2);
            break;
        }

        KipBeginCallback(&Inner);
        atomic_fetch_add(&g_TotalPushes, 1);
        if (MyThread.CallbackStack != &Inner)
        {
            atomic_store(&Args->Faulted, 3);
            break;
        }
        if ((PVOID)Inner.CallbackStack != (PVOID)&Outer)
        {
            atomic_store(&Args->Faulted, 4);
            break;
        }

        if (KipReturnFromCallback(&Inner) != STATUS_SUCCESS)
        {
            atomic_store(&Args->Faulted, 5);
            break;
        }
        atomic_fetch_add(&g_TotalPops, 1);
        if (MyThread.CallbackStack != &Outer)
        {
            atomic_store(&Args->Faulted, 6);
            break;
        }

        if (KipReturnFromCallback(&Outer) != STATUS_SUCCESS)
        {
            atomic_store(&Args->Faulted, 7);
            break;
        }
        atomic_fetch_add(&g_TotalPops, 1);
        if (MyThread.CallbackStack != NULL)
        {
            atomic_store(&Args->Faulted, 8);
            break;
        }

        atomic_fetch_add(&Args->CompletedCycles, 1);
        atomic_fetch_add(&g_TotalCycles, 1);
    }

    /* Final invariant: chain must be empty. */
    if (MyThread.CallbackStack != NULL && atomic_load(&Args->Faulted) == 0)
        atomic_store(&Args->Faulted, 9);

    KeUnregisterCurrentThread();
    return NULL;
}

static int
TestCrossThreadIsolation(void)
{
    pthread_t Workers[N_THREADS];
    struct WorkerArgs Args[N_THREADS];
    int Ok = 1;

    atomic_store(&g_TotalCycles, 0);
    atomic_store(&g_TotalPushes, 0);
    atomic_store(&g_TotalPops, 0);

    for (int i = 0; i < N_THREADS; i++)
    {
        Args[i].ThreadId = i;
        Args[i].Cycles = M_CYCLES;
        atomic_store(&Args[i].CompletedCycles, 0);
        atomic_store(&Args[i].Faulted, 0);

        if (pthread_create(&Workers[i], NULL, WorkerThread, &Args[i]) != 0)
        {
            fprintf(stderr, "FAIL: pthread_create worker %d\n", i);
            return 0;
        }
    }

    for (int i = 0; i < N_THREADS; i++)
        pthread_join(Workers[i], NULL);

    for (int i = 0; i < N_THREADS; i++)
    {
        int Fault = atomic_load(&Args[i].Faulted);
        if (Fault != 0)
        {
            fprintf(stderr, "FAIL: worker %d faulted with code %d "
                    "(see TestCrossThreadIsolation for codes)\n", i, Fault);
            Ok = 0;
        }
        int Done = atomic_load(&Args[i].CompletedCycles);
        if (Done != M_CYCLES)
        {
            fprintf(stderr, "FAIL: worker %d completed %d/%d cycles\n",
                    i, Done, M_CYCLES);
            Ok = 0;
        }
    }

    if (Ok)
    {
        printf("PASS: %d threads x %d cycles each, %d total push/pop pairs "
               "(pushes=%d, pops=%d)\n",
               N_THREADS, M_CYCLES,
               atomic_load(&g_TotalCycles),
               atomic_load(&g_TotalPushes),
               atomic_load(&g_TotalPops));
    }

    int ExpectedTotal = N_THREADS * M_CYCLES;
    int ExpectedPushes = ExpectedTotal * 2; /* nested-2 */
    int ExpectedPops = ExpectedTotal * 2;
    if (atomic_load(&g_TotalCycles) != ExpectedTotal ||
        atomic_load(&g_TotalPushes) != ExpectedPushes ||
        atomic_load(&g_TotalPops) != ExpectedPops)
    {
        fprintf(stderr, "FAIL: counter totals mismatch "
                "(cycles=%d/%d, pushes=%d/%d, pops=%d/%d)\n",
                atomic_load(&g_TotalCycles), ExpectedTotal,
                atomic_load(&g_TotalPushes), ExpectedPushes,
                atomic_load(&g_TotalPops), ExpectedPops);
        Ok = 0;
    }
    else
    {
        printf("PASS: aggregate counters match expected (cycles=%d, "
               "pushes=%d, pops=%d)\n",
               ExpectedTotal, ExpectedPushes, ExpectedPops);
    }

    return Ok;
}

int
main(void)
{
    int Ok = 1;

#if (NTOS_USER_NTDDI_VERSION >= NTOS_USER_NTDDI_WIN8)
    printf("== test_callout_stress (WIN8 layout, CallbackStack <-> LegoData "
           "alias) ==\n");
#else
    printf("== test_callout_stress (pre-WIN8 layout, dedicated "
           "CallbackStack slot) ==\n");
#endif

    Ok &= TestSinglePushPop();
    Ok &= TestLifoDiscipline();
    Ok &= TestCorruptedFrame();
#if (NTOS_USER_NTDDI_VERSION >= NTOS_USER_NTDDI_WIN8)
    Ok &= TestWin8Alias();
#endif
    Ok &= TestCrossThreadIsolation();

    return Ok ? 0 : 1;
}
