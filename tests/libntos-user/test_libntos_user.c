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

    return Ok ? 0 : 1;
}
