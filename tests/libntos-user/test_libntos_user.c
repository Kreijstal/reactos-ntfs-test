#include <ntifs.h>

#include <stdio.h>
#include <string.h>

#define TAG_TEST 0x74736554u

static int CompletionCalls;

static NTSTATUS
NTAPI
TestCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    (void)DeviceObject;
    (void)Irp;

    if (Context)
        (*(int *)Context)++;
    CompletionCalls++;
    return STATUS_SUCCESS;
}

static NTSTATUS
NTAPI
DispatchRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION Stack;

    (void)DeviceObject;

    Stack = IoGetCurrentIrpStackLocation(Irp);
    if (!Stack || Stack->MajorFunction != IRP_MJ_READ)
    {
        Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
        IoCompleteRequest(Irp, 0);
        return STATUS_INVALID_PARAMETER;
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = Stack->Parameters.Read.Length;
    IoCompleteRequest(Irp, 0);
    return STATUS_SUCCESS;
}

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

int
main(void)
{
    DRIVER_OBJECT DriverObject;
    PDEVICE_OBJECT DeviceObject = NULL;
    PIRP Irp;
    PIO_STACK_LOCATION Stack;
    KEVENT Event;
    LARGE_INTEGER Timeout;
    void *Memory;
    int CompletionContext = 0;
    int Ok = 1;

    memset(&DriverObject, 0, sizeof(DriverObject));
    DriverObject.MajorFunction[IRP_MJ_READ] = DispatchRead;

    Memory = ExAllocatePoolWithTag(NonPagedPool, 64, TAG_TEST);
    Ok &= Require(Memory != NULL, "ExAllocatePoolWithTag allocates memory");
    Ok &= Require(NtosUserPoolOutstandingAllocations() == 1,
                  "pool tracker records allocation");
    ExFreePoolWithTag(Memory, TAG_TEST);
    Ok &= Require(NtosUserPoolOutstandingAllocations() == 0,
                  "pool tracker records free");

    KeInitializeEvent(&Event, SynchronizationEvent, FALSE);
    Timeout.QuadPart = -10000000;
    Ok &= Require(!NT_SUCCESS(KeWaitForSingleObject(&Event, Executive, KernelMode,
                                                   FALSE, &Timeout)),
                  "KeWaitForSingleObject times out on unsignaled event");
    KeSetEvent(&Event, 0, FALSE);
    Ok &= Require(NT_SUCCESS(KeWaitForSingleObject(&Event, Executive, KernelMode,
                                                  FALSE, NULL)),
                  "KeWaitForSingleObject consumes signaled synchronization event");

    Ok &= Require(KeGetCurrentIrql() == PASSIVE_LEVEL, "initial IRQL is passive");
    {
        KIRQL OldIrql;

        KeRaiseIrql(DISPATCH_LEVEL, &OldIrql);
        Ok &= Require(OldIrql == PASSIVE_LEVEL && KeGetCurrentIrql() == DISPATCH_LEVEL,
                      "KeRaiseIrql updates shadow IRQL");
        KeLowerIrql(OldIrql);
        Ok &= Require(KeGetCurrentIrql() == PASSIVE_LEVEL,
                      "KeLowerIrql restores shadow IRQL");
    }

    Ok &= Require(NT_SUCCESS(IoCreateDevice(&DriverObject, 16, NULL, 0, 0, FALSE,
                                           &DeviceObject)),
                  "IoCreateDevice creates a device object");
    Ok &= Require(DeviceObject && DeviceObject->DeviceExtension != NULL,
                  "IoCreateDevice allocates device extension");

    Irp = IoAllocateIrp(2, FALSE);
    Ok &= Require(Irp != NULL, "IoAllocateIrp allocates an IRP");
    Stack = IoGetNextIrpStackLocation(Irp);
    Ok &= Require(Stack != NULL, "IoGetNextIrpStackLocation returns first frame");
    Stack->MajorFunction = IRP_MJ_READ;
    Stack->Parameters.Read.Length = 123;
    IoSetCompletionRoutine(Irp, TestCompletion, &CompletionContext, TRUE, TRUE, TRUE);
    Ok &= Require(NT_SUCCESS(IoCallDriver(DeviceObject, Irp)),
                  "IoCallDriver dispatches to driver MajorFunction");
    Ok &= Require(Irp->IoStatus.Information == 123,
                  "dispatch updates IRP IoStatus.Information");
    Ok &= Require(CompletionCalls == 1 && CompletionContext == 1,
                  "IoCompleteRequest invokes completion routine");

    IoFreeIrp(Irp);
    IoDeleteDevice(DeviceObject);

    Ok &= Require(NtosUserPoolOutstandingBytes() == 0,
                  "pool tracker has no leaked bytes");

    /* Phase A: queued spinlock primitives. */
    {
        KSPIN_LOCK Lock;
        KLOCK_QUEUE_HANDLE Handle;

        KeInitializeSpinLock(&Lock);

        KeAcquireInStackQueuedSpinLock(&Lock, &Handle);
        Ok &= Require(KeGetCurrentIrql() == DISPATCH_LEVEL,
                      "KeAcquireInStackQueuedSpinLock raises to DISPATCH_LEVEL");
        Ok &= Require(Handle.OldIrql == PASSIVE_LEVEL,
                      "queued spinlock stashes the prior IRQL on its stack handle");
        KeReleaseInStackQueuedSpinLock(&Handle);
        Ok &= Require(KeGetCurrentIrql() == PASSIVE_LEVEL,
                      "KeReleaseInStackQueuedSpinLock lowers IRQL back");

        KeAcquireInStackQueuedSpinLockRaiseToSynch(&Lock, &Handle);
        Ok &= Require(KeGetCurrentIrql() == SYNCH_LEVEL,
                      "RaiseToSynch variant raises to SYNCH_LEVEL");
        KeReleaseInStackQueuedSpinLock(&Handle);
    }

    /* Phase B: KTHREAD shape + per-pthread current-thread registration. */
    {
        KTHREAD Thread;

        Ok &= Require(KeGetCurrentThread() == NULL,
                      "before registration, KeGetCurrentThread is NULL");
        KeRegisterCurrentThread(&Thread);
        Ok &= Require(KeGetCurrentThread() == &Thread,
                      "after registration, KeGetCurrentThread yields the supplied PKTHREAD");
        Ok &= Require(Thread.KernelApcDisable == 0,
                      "registered thread starts with KernelApcDisable == 0");
        Ok &= Require(Thread.SpecialApcDisable == 0,
                      "registered thread starts with SpecialApcDisable == 0");
        Ok &= Require(Thread.ApcsDelivered == 0,
                      "registered thread starts with no APCs delivered");

        /* Smoke-check that the per-thread spinlock fields are usable. */
        {
            KLOCK_QUEUE_HANDLE Handle;

            KeAcquireInStackQueuedSpinLockRaiseToSynch(&Thread.ThreadLock, &Handle);
            KeReleaseInStackQueuedSpinLock(&Handle);
        }
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
        {
            KLOCK_QUEUE_HANDLE Handle;

            KeAcquireInStackQueuedSpinLockRaiseToSynch(&Thread.ApcQueueLock, &Handle);
            KeReleaseInStackQueuedSpinLock(&Handle);
        }
#endif

        KeUnregisterCurrentThread();
        Ok &= Require(KeGetCurrentThread() == NULL,
                      "after unregistration, KeGetCurrentThread is NULL again");
    }

    /* Phase C: single-threaded APC insert + dispatch. */
    {
        KTHREAD Thread;
        KAPC Apc1, Apc2;
        static int NormalCalls;
        static int LastSeen;

        void NTAPI NormalRoutine(void *Ctx, void *S1, void *S2)
        {
            (void)S1; (void)S2;
            NormalCalls++;
            LastSeen = (int)(ULONG_PTR)Ctx;
        }

        NormalCalls = 0;
        LastSeen = -1;

        KeRegisterCurrentThread(&Thread);

        KeInitializeApc(&Apc1, &Thread, OriginalApcEnvironment,
                        NULL, NULL, NormalRoutine, KernelProcessorMode,
                        (void *)(ULONG_PTR)0x11);
        KeInitializeApc(&Apc2, &Thread, OriginalApcEnvironment,
                        NULL, NULL, NormalRoutine, KernelProcessorMode,
                        (void *)(ULONG_PTR)0x22);

        Ok &= Require(KeInsertQueueApc(&Apc1, NULL, NULL, KernelProcessorMode),
                      "KeInsertQueueApc accepts a fresh APC");
        Ok &= Require(Apc1.Inserted == TRUE,
                      "inserted APC reports Inserted == TRUE");
        Ok &= Require(Thread.ApcState.KernelApcPending == TRUE,
                      "queueing a kernel APC sets KernelApcPending");

        Ok &= Require(KeInsertQueueApc(&Apc1, NULL, NULL, KernelProcessorMode) == FALSE,
                      "double-insert of the same APC is rejected");

        Ok &= Require(KeInsertQueueApc(&Apc2, NULL, NULL, KernelProcessorMode),
                      "second distinct APC queues alongside the first");

        {
            ULONG Drained = KiDispatchPendingApc(KernelProcessorMode);
            Ok &= Require(Drained == 2,
                          "KiDispatchPendingApc drains both queued APCs");
        }
        Ok &= Require(NormalCalls == 2,
                      "both NormalRoutine bodies ran exactly once each");
        Ok &= Require(LastSeen == 0x22,
                      "APCs are dispatched FIFO (Apc2's context wins)");
        Ok &= Require(Thread.ApcsDelivered == 2,
                      "ApcsDelivered tracks delivered APCs");
        Ok &= Require(Thread.ApcState.KernelApcPending == FALSE,
                      "KernelApcPending clears once the queue is empty");
        Ok &= Require(Apc1.Inserted == FALSE && Apc2.Inserted == FALSE,
                      "delivered APCs report Inserted == FALSE");

        Ok &= Require(KiDispatchPendingApc(KernelProcessorMode) == 0,
                      "dispatching a drained queue is a no-op");

        KeUnregisterCurrentThread();
    }

    return Ok ? 0 : 1;
}
