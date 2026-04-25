#include <ntos_user.h>

#include <stdlib.h>
#include <string.h>

PIRP
NTAPI
IoAllocateIrp(UCHAR StackSize, BOOLEAN ChargeQuota)
{
    PIRP Irp;

    (void)ChargeQuota;

    if (StackSize == 0)
        return NULL;

    Irp = calloc(1, sizeof(*Irp));
    if (!Irp)
        return NULL;

    Irp->Stack = calloc(StackSize, sizeof(*Irp->Stack));
    if (!Irp->Stack)
    {
        free(Irp);
        return NULL;
    }

    Irp->StackCount = StackSize;
    Irp->CurrentLocation = StackSize;
    return Irp;
}

void
NTAPI
IoFreeIrp(PIRP Irp)
{
    if (!Irp)
        return;

    free(Irp->Stack);
    free(Irp);
}

PIO_STACK_LOCATION
NTAPI
IoGetCurrentIrpStackLocation(PIRP Irp)
{
    if (!Irp || Irp->CurrentLocation >= Irp->StackCount)
        return NULL;

    return &Irp->Stack[Irp->CurrentLocation];
}

PIO_STACK_LOCATION
NTAPI
IoGetNextIrpStackLocation(PIRP Irp)
{
    if (!Irp || Irp->CurrentLocation == 0)
        return NULL;

    return &Irp->Stack[Irp->CurrentLocation - 1];
}

void
NTAPI
IoSetNextIrpStackLocation(PIRP Irp)
{
    if (Irp && Irp->CurrentLocation > 0)
        Irp->CurrentLocation--;
}

void
NTAPI
IoSetCompletionRoutine(PIRP Irp,
                       PIO_COMPLETION_ROUTINE CompletionRoutine,
                       PVOID Context,
                       BOOLEAN InvokeOnSuccess,
                       BOOLEAN InvokeOnError,
                       BOOLEAN InvokeOnCancel)
{
    PIO_STACK_LOCATION Stack;

    Stack = IoGetNextIrpStackLocation(Irp);
    if (!Stack)
        return;

    Stack->CompletionRoutine = CompletionRoutine;
    Stack->Context = Context;
    Stack->Control = 0;
    if (InvokeOnSuccess)
        Stack->Control |= SL_INVOKE_ON_SUCCESS;
    if (InvokeOnError)
        Stack->Control |= SL_INVOKE_ON_ERROR;
    if (InvokeOnCancel)
        Stack->Control |= SL_INVOKE_ON_CANCEL;
}

NTSTATUS
NTAPI
IoCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION Stack;
    PDRIVER_DISPATCH Dispatch;

    if (!DeviceObject || !Irp || !DeviceObject->DriverObject)
        return STATUS_INVALID_PARAMETER;

    IoSetNextIrpStackLocation(Irp);
    Stack = IoGetCurrentIrpStackLocation(Irp);
    if (!Stack)
        return STATUS_INVALID_PARAMETER;

    Stack->DeviceObject = DeviceObject;
    Dispatch = DeviceObject->DriverObject->MajorFunction[Stack->MajorFunction];
    if (!Dispatch)
        return STATUS_NOT_IMPLEMENTED;

    return Dispatch(DeviceObject, Irp);
}

void
NTAPI
IoCompleteRequest(PIRP Irp, UCHAR PriorityBoost)
{
    (void)PriorityBoost;

    if (!Irp)
        return;

    while (Irp->CurrentLocation < Irp->StackCount)
    {
        PIO_STACK_LOCATION Stack = &Irp->Stack[Irp->CurrentLocation];
        BOOLEAN Invoke = FALSE;

        if (NT_SUCCESS(Irp->IoStatus.Status) && (Stack->Control & SL_INVOKE_ON_SUCCESS))
            Invoke = TRUE;
        if (!NT_SUCCESS(Irp->IoStatus.Status) && (Stack->Control & SL_INVOKE_ON_ERROR))
            Invoke = TRUE;

        if (Invoke && Stack->CompletionRoutine)
            Stack->CompletionRoutine(Stack->DeviceObject, Irp, Stack->Context);

        Irp->CurrentLocation++;
    }
}

NTSTATUS
NTAPI
IofCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    return IoCallDriver(DeviceObject, Irp);
}

void
NTAPI
IofCompleteRequest(PIRP Irp, UCHAR PriorityBoost)
{
    IoCompleteRequest(Irp, PriorityBoost);
}
