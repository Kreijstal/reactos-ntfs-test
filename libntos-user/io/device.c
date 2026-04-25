#include <ntos_user.h>

#include <stdlib.h>
#include <string.h>

NTSTATUS
NTAPI
IoCreateDevice(PDRIVER_OBJECT DriverObject,
               ULONG DeviceExtensionSize,
               PVOID DeviceName OPTIONAL,
               ULONG DeviceType,
               ULONG DeviceCharacteristics,
               BOOLEAN Exclusive,
               PDEVICE_OBJECT *DeviceObject)
{
    PDEVICE_OBJECT Device;

    (void)DeviceName;
    (void)Exclusive;

    if (!DriverObject || !DeviceObject)
        return STATUS_INVALID_PARAMETER;

    Device = calloc(1, sizeof(*Device) + DeviceExtensionSize);
    if (!Device)
        return STATUS_NO_MEMORY;

    Device->Type = 3;
    Device->Size = sizeof(*Device) + DeviceExtensionSize;
    Device->DriverObject = DriverObject;
    Device->DeviceExtension = DeviceExtensionSize ? (Device + 1) : NULL;
    Device->DeviceType = DeviceType;
    Device->Characteristics = DeviceCharacteristics;
    Device->StackSize = 1;
    Device->NextDevice = DriverObject->DeviceObject;
    DriverObject->DeviceObject = Device;
    *DeviceObject = Device;

    return STATUS_SUCCESS;
}

void
NTAPI
IoDeleteDevice(PDEVICE_OBJECT DeviceObject)
{
    PDRIVER_OBJECT DriverObject;
    PDEVICE_OBJECT *Link;

    if (!DeviceObject)
        return;

    DriverObject = DeviceObject->DriverObject;
    if (DriverObject)
    {
        Link = &DriverObject->DeviceObject;
        while (*Link)
        {
            if (*Link == DeviceObject)
            {
                *Link = DeviceObject->NextDevice;
                break;
            }
            Link = &(*Link)->NextDevice;
        }
    }

    memset(DeviceObject, 0xDD, sizeof(*DeviceObject));
    free(DeviceObject);
}

PDEVICE_OBJECT
NTAPI
IoAttachDeviceToDeviceStack(PDEVICE_OBJECT SourceDevice, PDEVICE_OBJECT TargetDevice)
{
    if (!SourceDevice || !TargetDevice)
        return NULL;

    SourceDevice->AttachedDevice = TargetDevice;
    return TargetDevice;
}

void
NTAPI
IoDetachDevice(PDEVICE_OBJECT TargetDevice)
{
    (void)TargetDevice;
}
