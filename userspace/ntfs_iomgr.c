/*
 * The kernel under a mounted NTFS volume in the userspace harness: the parts
 * of the I/O manager, object manager, cache manager, FsRtl, security
 * reference monitor and registry that the driver's request paths use once
 * ntfs_fixture.c mounts a volume and sends it IRPs.
 *
 * Model (single thread, no real memory manager):
 *   - IRPs complete synchronously; completion routines run as in
 *     IofCompleteRequest; posted work items run when they are queued.
 *   - File objects are reference counted; the last dereference sends
 *     IRP_MJ_CLOSE to the device they belong to, as the object manager does.
 *   - The cache manager is write-through with no cache: CcCopyRead /
 *     CcCopyWrite turn into paging reads/writes sent to the file system, the
 *     same IRPs Mm would send to fill or flush a cache page.  Nothing is ever
 *     dirty in a cache, so flushes and purges have nothing to do.
 *   - No image sections or mapped views exist, so Mm's section checks hold.
 *   - Byte-range locks and directory change notification have no requests
 *     creating them here (FsRtlProcessFileLock and FsRtlNotifyFullChange-
 *     Directory abort in ntfs_kernel.c), so the checks against them pass and
 *     reports have no watcher to reach.
 *   - The requestor is a kernel-mode caller whose token holds SYSTEM,
 *     Administrators and Everyone; access checks follow the DACL for user
 *     mode and grant everything for kernel mode, as SeAccessCheck does.
 *   - The registry holds one value: the NTFS service's write-support switch,
 *     answered from the fixture (NtfsFixtureRegistryWriteSupport).
 */

/* ======================================================================
 * Threads, processes, work items
 * ====================================================================== */
KPROCESSOR_MODE NTAPI ExGetPreviousMode(VOID) { return KernelMode; }
HANDLE NTAPI PsGetProcessId(PEPROCESS Process) { (void)Process; return (HANDLE)(ULONG_PTR)4; }
HANDLE NTAPI PsGetCurrentProcessId(VOID) { return (HANDLE)(ULONG_PTR)4; }

VOID NTAPI ExQueueWorkItem(PWORK_QUEUE_ITEM WorkItem, WORK_QUEUE_TYPE QueueType)
{
    (void)QueueType;
    /* A worker thread would run it later; nothing else runs meanwhile. */
    WorkItem->WorkerRoutine(WorkItem->Parameter);
}

/* ======================================================================
 * Object manager: file objects and handles
 * ====================================================================== */
#define MAX_OBJECTS 4096
static struct { PVOID Object; LONG References; BOOLEAN Close; } g_Objects[MAX_OBJECTS];

static int
ObjectSlot(PVOID Object)
{
    int i;
    for (i = 0; i < MAX_OBJECTS; i++)
        if (g_Objects[i].Object == Object)
            return i;
    return -1;
}

/* A file object the object manager owns: closed on the last dereference. */
VOID
HarnessRegisterFileObject(PFILE_OBJECT FileObject)
{
    int i = ObjectSlot(NULL);
    if (i < 0)
    {
        fprintf(stderr, "ntfs_iomgr: object table full\n");
        abort();
    }
    g_Objects[i].Object = FileObject;
    g_Objects[i].References = 1;
    g_Objects[i].Close = TRUE;
}

static VOID SendClose(PFILE_OBJECT FileObject);

VOID FASTCALL ObfReferenceObject(PVOID Object)
{
    int i = ObjectSlot(Object);
    if (i >= 0)
        g_Objects[i].References++;
}

VOID FASTCALL ObfDereferenceObject(PVOID Object)
{
    int i = ObjectSlot(Object);

    if (i < 0)
        return;     /* not an object the harness tracks (token, process...) */
    if (g_Objects[i].References <= 0)
    {
        fprintf(stderr, "ntfs_iomgr: dereference of object %p with no reference\n", Object);
        abort();
    }
    if (--g_Objects[i].References != 0)
        return;
    g_Objects[i].Object = NULL;
    if (g_Objects[i].Close)
        SendClose(Object);
}

#define MAX_HANDLES 256
static PFILE_OBJECT g_Handles[MAX_HANDLES];

HANDLE
IoHandleForFixture(PFILE_OBJECT FileObject)
{
    int i;
    for (i = 0; i < MAX_HANDLES; i++)
        if (g_Handles[i] == FileObject)
            return (HANDLE)(ULONG_PTR)(0x1000 + 4 * i);
    for (i = 0; i < MAX_HANDLES; i++)
    {
        if (g_Handles[i] == NULL)
        {
            g_Handles[i] = FileObject;
            return (HANDLE)(ULONG_PTR)(0x1000 + 4 * i);
        }
    }
    abort();
}

static VOID
ForgetHandles(PFILE_OBJECT FileObject)
{
    int i;
    for (i = 0; i < MAX_HANDLES; i++)
        if (g_Handles[i] == FileObject)
            g_Handles[i] = NULL;
}

NTSTATUS NTAPI ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK DesiredAccess,
                                         POBJECT_TYPE ObjectType, KPROCESSOR_MODE AccessMode,
                                         PVOID *Object, POBJECT_HANDLE_INFORMATION HandleInformation)
{
    ULONG_PTR h = (ULONG_PTR)Handle;
    PFILE_OBJECT FileObject;

    (void)DesiredAccess; (void)AccessMode;
    if (h < 0x1000 || (h - 0x1000) % 4 || (h - 0x1000) / 4 >= MAX_HANDLES ||
        (FileObject = g_Handles[(h - 0x1000) / 4]) == NULL)
        return STATUS_INVALID_HANDLE;
    if (ObjectType != NULL && ObjectType != *IoFileObjectType)
        return STATUS_OBJECT_TYPE_MISMATCH;
    ObfReferenceObject(FileObject);
    *Object = FileObject;
    if (HandleInformation)
    {
        HandleInformation->HandleAttributes = 0;
        HandleInformation->GrantedAccess = FILE_ALL_ACCESS;
    }
    return STATUS_SUCCESS;
}

/* ======================================================================
 * IRPs
 * ====================================================================== */
#define MAX_COMPLETED 1024
static PIRP g_Completed[MAX_COMPLETED];

BOOLEAN
IoIrpCompleted(PIRP Irp)
{
    int i;
    for (i = 0; i < MAX_COMPLETED; i++)
        if (g_Completed[i] == Irp)
            return TRUE;
    return FALSE;
}

static VOID
MarkCompleted(PIRP Irp, BOOLEAN Completed)
{
    int i;
    for (i = 0; i < MAX_COMPLETED; i++)
    {
        if (Completed ? g_Completed[i] == NULL : g_Completed[i] == Irp)
        {
            g_Completed[i] = Completed ? Irp : NULL;
            return;
        }
    }
    if (Completed)
        abort();
}

VOID
HarnessForgetIrp(PIRP Irp)
{
    MarkCompleted(Irp, FALSE);
}

NTSTATUS FASTCALL IofCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION Stack;

    Irp->CurrentLocation--;
    if (Irp->CurrentLocation <= 0)
    {
        fprintf(stderr, "ntfs_iomgr: IRP %p ran out of stack locations\n", Irp);
        abort();
    }
    Irp->Tail.Overlay.CurrentStackLocation--;
    Stack = IoGetCurrentIrpStackLocation(Irp);
    Stack->DeviceObject = DeviceObject;
    return DeviceObject->DriverObject->MajorFunction[Stack->MajorFunction](DeviceObject, Irp);
}

/* IofCompleteRequest: completion routines from the completing driver's
 * location upwards, then the I/O manager's part of completion. */
VOID FASTCALL IofCompleteRequest(PIRP Irp, CCHAR PriorityBoost)
{
    PIO_STACK_LOCATION StackPtr;
    NTSTATUS Status;

    (void)PriorityBoost;
    if (IoIrpCompleted(Irp))
    {
        fprintf(stderr, "ntfs_iomgr: IRP %p completed twice\n", Irp);
        abort();
    }
    for (StackPtr = IoGetCurrentIrpStackLocation(Irp), Irp->CurrentLocation++,
         Irp->Tail.Overlay.CurrentStackLocation++;
         Irp->CurrentLocation <= Irp->StackCount + 1;
         StackPtr++, Irp->CurrentLocation++, Irp->Tail.Overlay.CurrentStackLocation++)
    {
        Irp->PendingReturned = (StackPtr->Control & SL_PENDING_RETURNED) != 0;
        if (StackPtr->CompletionRoutine &&
            ((NT_SUCCESS(Irp->IoStatus.Status) && (StackPtr->Control & SL_INVOKE_ON_SUCCESS)) ||
             (!NT_SUCCESS(Irp->IoStatus.Status) && (StackPtr->Control & SL_INVOKE_ON_ERROR)) ||
             (Irp->Cancel && (StackPtr->Control & SL_INVOKE_ON_CANCEL))))
        {
            PDEVICE_OBJECT DeviceObject = (Irp->CurrentLocation == Irp->StackCount + 1) ? NULL :
                                          IoGetCurrentIrpStackLocation(Irp)->DeviceObject;
            PIO_COMPLETION_ROUTINE Routine = StackPtr->CompletionRoutine;
            PVOID Context = StackPtr->Context;

            StackPtr->CompletionRoutine = NULL;
            Status = Routine(DeviceObject, Irp, Context);
            if (Status == STATUS_MORE_PROCESSING_REQUIRED)
                return;
        }
        else if (Irp->CurrentLocation <= Irp->StackCount && Irp->PendingReturned)
        {
            IoMarkIrpPending(Irp);
        }
        StackPtr->CompletionRoutine = NULL;
        StackPtr->Control = 0;
    }
    if (Irp->UserIosb)
        *Irp->UserIosb = Irp->IoStatus;
    if (Irp->UserEvent)
        KeSetEvent(Irp->UserEvent, 0, FALSE);
    MarkCompleted(Irp, TRUE);
}

static PIRP
BuildRequest(UCHAR Major, PDEVICE_OBJECT DeviceObject, PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock)
{
    PIRP Irp = IoAllocateIrp(DeviceObject->StackSize, FALSE);
    PIO_STACK_LOCATION Next;

    if (Irp == NULL)
        return NULL;
    Irp->UserEvent = Event;
    Irp->UserIosb = IoStatusBlock;
    Irp->Tail.Overlay.Thread = PsGetCurrentThread();
    Irp->RequestorMode = KernelMode;
    Next = IoGetNextIrpStackLocation(Irp);
    Next->MajorFunction = Major;
    return Irp;
}

PIRP NTAPI IoBuildSynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT DeviceObject,
                                        PVOID Buffer, ULONG Length,
                                        PLARGE_INTEGER StartingOffset, PKEVENT Event,
                                        PIO_STATUS_BLOCK IoStatusBlock)
{
    PIRP Irp = BuildRequest((UCHAR)MajorFunction, DeviceObject, Event, IoStatusBlock);
    PIO_STACK_LOCATION Next;

    if (Irp == NULL)
        return NULL;
    Next = IoGetNextIrpStackLocation(Irp);
    if (MajorFunction == IRP_MJ_READ || MajorFunction == IRP_MJ_WRITE)
    {
        Irp->UserBuffer = Buffer;
        Next->Parameters.Read.Length = Length;
        if (StartingOffset)
            Next->Parameters.Read.ByteOffset = *StartingOffset;
        if (DeviceObject->Flags & DO_DIRECT_IO)
        {
            IoAllocateMdl(Buffer, Length, FALSE, FALSE, Irp);
            MmBuildMdlForNonPagedPool(Irp->MdlAddress);
        }
        else
            Irp->AssociatedIrp.SystemBuffer = Buffer;
    }
    return Irp;
}

PIRP NTAPI IoBuildDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT DeviceObject,
                                         PVOID InputBuffer, ULONG InputBufferLength,
                                         PVOID OutputBuffer, ULONG OutputBufferLength,
                                         BOOLEAN InternalDeviceIoControl, PKEVENT Event,
                                         PIO_STATUS_BLOCK IoStatusBlock)
{
    PIRP Irp = BuildRequest(InternalDeviceIoControl ? IRP_MJ_INTERNAL_DEVICE_CONTROL : IRP_MJ_DEVICE_CONTROL,
                            DeviceObject, Event, IoStatusBlock);
    PIO_STACK_LOCATION Next;

    if (Irp == NULL)
        return NULL;
    Next = IoGetNextIrpStackLocation(Irp);
    Next->Parameters.DeviceIoControl.IoControlCode = IoControlCode;
    Next->Parameters.DeviceIoControl.InputBufferLength = InputBufferLength;
    Next->Parameters.DeviceIoControl.OutputBufferLength = OutputBufferLength;
    /* METHOD_BUFFERED and the direct methods: one system buffer in;
     * the harness's storage device answers from it. */
    Irp->AssociatedIrp.SystemBuffer = InputBuffer ? InputBuffer : OutputBuffer;
    Irp->UserBuffer = OutputBuffer;
    Next->Parameters.DeviceIoControl.Type3InputBuffer = InputBuffer;
    return Irp;
}

BOOLEAN NTAPI IoIsOperationSynchronous(PIRP Irp)
{
    PFILE_OBJECT FileObject = IoGetCurrentIrpStackLocation(Irp)->FileObject;

    if ((Irp->Flags & IRP_SYNCHRONOUS_PAGING_IO) || (Irp->Flags & IRP_SYNCHRONOUS_API))
        return TRUE;
    if (FileObject && (FileObject->Flags & FO_SYNCHRONOUS_IO) && !(Irp->Flags & IRP_PAGING_IO))
        return TRUE;
    return FALSE;
}

PEPROCESS NTAPI IoGetRequestorProcess(PIRP Irp)
{
    (void)Irp;
    return IoGetCurrentProcess();
}

PDEVICE_OBJECT NTAPI IoGetRelatedDeviceObject(PFILE_OBJECT FileObject)
{
    if (FileObject->Vpb && FileObject->Vpb->DeviceObject)
        return FileObject->Vpb->DeviceObject;
    if (!(FileObject->Flags & FO_DIRECT_DEVICE_OPEN) && FileObject->DeviceObject->Vpb &&
        FileObject->DeviceObject->Vpb->DeviceObject)
        return FileObject->DeviceObject->Vpb->DeviceObject;
    return FileObject->DeviceObject;
}

/* ======================================================================
 * Devices and file systems
 * ====================================================================== */
NTSTATUS NTAPI IoCreateDevice(PDRIVER_OBJECT DriverObject, ULONG DeviceExtensionSize,
                              PUNICODE_STRING DeviceName, DEVICE_TYPE DeviceType,
                              ULONG DeviceCharacteristics, BOOLEAN Exclusive,
                              PDEVICE_OBJECT *DeviceObject)
{
    PDEVICE_OBJECT Device = calloc(1, sizeof(DEVICE_OBJECT) + DeviceExtensionSize);

    (void)DeviceName; (void)Exclusive;
    if (Device == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Device->Type = IO_TYPE_DEVICE;
    Device->Size = (USHORT)(sizeof(DEVICE_OBJECT) + DeviceExtensionSize);
    Device->DriverObject = DriverObject;
    Device->DeviceType = DeviceType;
    Device->Characteristics = DeviceCharacteristics;
    Device->StackSize = 1;
    Device->Flags = DO_DEVICE_INITIALIZING;
    Device->DeviceExtension = DeviceExtensionSize ? (PVOID)(Device + 1) : NULL;
    if (DeviceType == FILE_DEVICE_DISK || DeviceType == FILE_DEVICE_DISK_FILE_SYSTEM)
        Device->SectorSize = 512;
    *DeviceObject = Device;
    return STATUS_SUCCESS;
}

VOID NTAPI IoDeleteDevice(PDEVICE_OBJECT DeviceObject)
{
    /* Kept: file objects of a dismounted volume may still point at it. */
    DeviceObject->Flags |= DO_DEVICE_INITIALIZING;
}

VOID NTAPI IoRegisterFileSystem(PDEVICE_OBJECT DeviceObject) { (void)DeviceObject; }
VOID NTAPI IoUnregisterFileSystem(PDEVICE_OBJECT DeviceObject) { (void)DeviceObject; }

NTSTATUS NTAPI FsRtlRegisterFileSystemFilterCallbacks(PDRIVER_OBJECT FilterDriverObject,
                                                      PFS_FILTER_CALLBACKS Callbacks)
{
    (void)FilterDriverObject; (void)Callbacks;
    return STATUS_SUCCESS;
}

/* ======================================================================
 * Share access (io/iomgr/util.c)
 * ====================================================================== */
static VOID
AccessOf(ACCESS_MASK DesiredAccess, ULONG DesiredShareAccess, PBOOLEAN R, PBOOLEAN W, PBOOLEAN D,
         PBOOLEAN SR, PBOOLEAN SW, PBOOLEAN SD)
{
    *R = (DesiredAccess & (FILE_READ_DATA | FILE_EXECUTE)) != 0;
    *W = (DesiredAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    *D = (DesiredAccess & DELETE) != 0;
    *SR = (DesiredShareAccess & FILE_SHARE_READ) != 0;
    *SW = (DesiredShareAccess & FILE_SHARE_WRITE) != 0;
    *SD = (DesiredShareAccess & FILE_SHARE_DELETE) != 0;
}

NTSTATUS NTAPI IoCheckShareAccess(ACCESS_MASK DesiredAccess, ULONG DesiredShareAccess,
                                  PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess, BOOLEAN Update)
{
    BOOLEAN R, W, D, SR, SW, SD;

    AccessOf(DesiredAccess, DesiredShareAccess, &R, &W, &D, &SR, &SW, &SD);
    FileObject->ReadAccess = R;
    FileObject->WriteAccess = W;
    FileObject->DeleteAccess = D;
    if (!(R || W || D))
        return STATUS_SUCCESS;
    FileObject->SharedRead = SR;
    FileObject->SharedWrite = SW;
    FileObject->SharedDelete = SD;
    if ((R && ShareAccess->SharedRead < ShareAccess->OpenCount) ||
        (W && ShareAccess->SharedWrite < ShareAccess->OpenCount) ||
        (D && ShareAccess->SharedDelete < ShareAccess->OpenCount) ||
        (ShareAccess->Readers != 0 && !SR) ||
        (ShareAccess->Writers != 0 && !SW) ||
        (ShareAccess->Deleters != 0 && !SD))
        return STATUS_SHARING_VIOLATION;
    if (Update)
    {
        ShareAccess->OpenCount++;
        ShareAccess->Readers += R;
        ShareAccess->Writers += W;
        ShareAccess->Deleters += D;
        ShareAccess->SharedRead += SR;
        ShareAccess->SharedWrite += SW;
        ShareAccess->SharedDelete += SD;
    }
    return STATUS_SUCCESS;
}

VOID NTAPI IoSetShareAccess(ACCESS_MASK DesiredAccess, ULONG DesiredShareAccess,
                            PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess)
{
    BOOLEAN R, W, D, SR, SW, SD;

    AccessOf(DesiredAccess, DesiredShareAccess, &R, &W, &D, &SR, &SW, &SD);
    FileObject->ReadAccess = R;
    FileObject->WriteAccess = W;
    FileObject->DeleteAccess = D;
    if (!(R || W || D))
    {
        memset(ShareAccess, 0, sizeof(*ShareAccess));
        return;
    }
    FileObject->SharedRead = SR;
    FileObject->SharedWrite = SW;
    FileObject->SharedDelete = SD;
    ShareAccess->OpenCount = 1;
    ShareAccess->Readers = R;
    ShareAccess->Writers = W;
    ShareAccess->Deleters = D;
    ShareAccess->SharedRead = SR;
    ShareAccess->SharedWrite = SW;
    ShareAccess->SharedDelete = SD;
}

VOID NTAPI IoRemoveShareAccess(PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess)
{
    if (!(FileObject->ReadAccess || FileObject->WriteAccess || FileObject->DeleteAccess))
        return;
    if (ShareAccess->OpenCount == 0)
    {
        fprintf(stderr, "ntfs_iomgr: IoRemoveShareAccess with no open recorded\n");
        abort();
    }
    ShareAccess->OpenCount--;
    ShareAccess->Readers -= FileObject->ReadAccess;
    ShareAccess->Writers -= FileObject->WriteAccess;
    ShareAccess->Deleters -= FileObject->DeleteAccess;
    ShareAccess->SharedRead -= FileObject->SharedRead;
    ShareAccess->SharedWrite -= FileObject->SharedWrite;
    ShareAccess->SharedDelete -= FileObject->SharedDelete;
}

VOID NTAPI IoUpdateShareAccess(PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess)
{
    if (!(FileObject->ReadAccess || FileObject->WriteAccess || FileObject->DeleteAccess))
        return;
    ShareAccess->OpenCount++;
    ShareAccess->Readers += FileObject->ReadAccess;
    ShareAccess->Writers += FileObject->WriteAccess;
    ShareAccess->Deleters += FileObject->DeleteAccess;
    ShareAccess->SharedRead += FileObject->SharedRead;
    ShareAccess->SharedWrite += FileObject->SharedWrite;
    ShareAccess->SharedDelete += FileObject->SharedDelete;
}

/* ======================================================================
 * EA buffers (IoCheckEaBufferValidity, MS docs / io/iomgr/util.c)
 * ====================================================================== */
NTSTATUS NTAPI IoCheckEaBufferValidity(PFILE_FULL_EA_INFORMATION EaBuffer, ULONG EaLength,
                                       PULONG ErrorOffset)
{
    PFILE_FULL_EA_INFORMATION Ea = EaBuffer;
    ULONG Offset = 0;

    for (;;)
    {
        ULONG Remaining = EaLength - Offset, Size;

        if (Remaining < FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName) + 1)
            break;
        Size = FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName) + Ea->EaNameLength + 1 + Ea->EaValueLength;
        if (Size > Remaining || Ea->EaName[Ea->EaNameLength] != '\0')
            break;
        if (Ea->NextEntryOffset == 0)
            return STATUS_SUCCESS;
        if (Ea->NextEntryOffset < ALIGN_UP_BY(Size, sizeof(ULONG)) || (Ea->NextEntryOffset & 3) ||
            Ea->NextEntryOffset > Remaining)
            break;
        Offset += Ea->NextEntryOffset;
        Ea = (PFILE_FULL_EA_INFORMATION)((PUCHAR)EaBuffer + Offset);
    }
    *ErrorOffset = Offset;
    return STATUS_EA_LIST_INCONSISTENT;
}

/* ======================================================================
 * Memory descriptors and sections
 * ====================================================================== */
VOID NTAPI IoBuildPartialMdl(PMDL SourceMdl, PMDL TargetMdl, PVOID VirtualAddress, ULONG Length)
{
    (void)SourceMdl;
    TargetMdl->StartVa = PAGE_ALIGN(VirtualAddress);
    TargetMdl->ByteOffset = BYTE_OFFSET(VirtualAddress);
    TargetMdl->ByteCount = Length;
    TargetMdl->MappedSystemVa = VirtualAddress;
    TargetMdl->MdlFlags |= MDL_SOURCE_IS_NONPAGED_POOL | MDL_PARTIAL;
}

PVOID NTAPI MmMapLockedPagesSpecifyCache(PMDL MemoryDescriptorList, KPROCESSOR_MODE AccessMode,
                                         MEMORY_CACHING_TYPE CacheType, PVOID BaseAddress,
                                         ULONG BugCheckOnFailure, ULONG Priority)
{
    (void)AccessMode; (void)CacheType; (void)BaseAddress; (void)BugCheckOnFailure; (void)Priority;
    MemoryDescriptorList->MappedSystemVa = (PUCHAR)MemoryDescriptorList->StartVa + MemoryDescriptorList->ByteOffset;
    MemoryDescriptorList->MdlFlags |= MDL_MAPPED_TO_SYSTEM_VA;
    return MemoryDescriptorList->MappedSystemVa;
}

VOID NTAPI MmProbeAndLockPages(PMDL MemoryDescriptorList, KPROCESSOR_MODE AccessMode,
                               LOCK_OPERATION Operation)
{
    (void)AccessMode; (void)Operation;
    MemoryDescriptorList->MdlFlags |= MDL_PAGES_LOCKED;
}

VOID NTAPI MmUnlockPages(PMDL MemoryDescriptorList)
{
    if (!(MemoryDescriptorList->MdlFlags & MDL_PAGES_LOCKED))
    {
        fprintf(stderr, "ntfs_iomgr: MmUnlockPages of an MDL that is not locked\n");
        abort();
    }
    MemoryDescriptorList->MdlFlags &= ~MDL_PAGES_LOCKED;
}

/* No image section or mapped view exists in the harness. */
BOOLEAN NTAPI MmCanFileBeTruncated(PSECTION_OBJECT_POINTERS SectionPointer, PLARGE_INTEGER NewFileSize)
{
    (void)SectionPointer; (void)NewFileSize;
    return TRUE;
}

BOOLEAN NTAPI MmFlushImageSection(PSECTION_OBJECT_POINTERS SectionObjectPointer, MMFLUSH_TYPE FlushType)
{
    (void)SectionObjectPointer; (void)FlushType;
    return TRUE;
}

BOOLEAN NTAPI MmForceSectionClosed(PSECTION_OBJECT_POINTERS SectionObjectPointer, BOOLEAN DelayClose)
{
    (void)SectionObjectPointer; (void)DelayClose;
    return TRUE;
}

/* ======================================================================
 * Cache manager: write-through, no cache
 * ====================================================================== */
typedef struct _HARNESS_CACHE_MAP
{
    CC_FILE_SIZES Sizes;
    ULONG Opens;
} HARNESS_CACHE_MAP, *PHARNESS_CACHE_MAP;

VOID NTAPI CcInitializeCacheMap(PFILE_OBJECT FileObject, PCC_FILE_SIZES FileSizes, BOOLEAN PinAccess,
                                PCACHE_MANAGER_CALLBACKS Callbacks, PVOID LazyWriteContext)
{
    PHARNESS_CACHE_MAP Map = FileObject->SectionObjectPointer->SharedCacheMap;

    (void)PinAccess; (void)Callbacks; (void)LazyWriteContext;
    if (Map == NULL)
    {
        Map = calloc(1, sizeof(*Map));
        FileObject->SectionObjectPointer->SharedCacheMap = Map;
        Map->Sizes = *FileSizes;
    }
    if (FileObject->PrivateCacheMap == NULL)
    {
        Map->Opens++;
        FileObject->PrivateCacheMap = Map;
    }
}

BOOLEAN NTAPI CcUninitializeCacheMap(PFILE_OBJECT FileObject, PLARGE_INTEGER TruncateSize,
                                     PCACHE_UNINITIALIZE_EVENT UninitializeCompleteEvent)
{
    PHARNESS_CACHE_MAP Map = FileObject->SectionObjectPointer ?
                             FileObject->SectionObjectPointer->SharedCacheMap : NULL;

    if (Map != NULL)
    {
        if (TruncateSize)
        {
            Map->Sizes.FileSize = *TruncateSize;
            if (Map->Sizes.ValidDataLength.QuadPart > TruncateSize->QuadPart)
                Map->Sizes.ValidDataLength = *TruncateSize;
        }
        if (FileObject->PrivateCacheMap != NULL)
        {
            FileObject->PrivateCacheMap = NULL;
            if (--Map->Opens == 0)
            {
                FileObject->SectionObjectPointer->SharedCacheMap = NULL;
                free(Map);
            }
        }
    }
    if (UninitializeCompleteEvent)
        KeSetEvent(&UninitializeCompleteEvent->Event, 0, FALSE);
    return TRUE;
}

VOID NTAPI CcSetFileSizes(PFILE_OBJECT FileObject, PCC_FILE_SIZES FileSizes)
{
    PHARNESS_CACHE_MAP Map = FileObject->SectionObjectPointer->SharedCacheMap;
    if (Map != NULL)
        Map->Sizes = *FileSizes;
}

PLARGE_INTEGER NTAPI CcGetFileSizePointer(PFILE_OBJECT FileObject)
{
    PHARNESS_CACHE_MAP Map = FileObject->SectionObjectPointer->SharedCacheMap;
    return Map ? &Map->Sizes.FileSize : NULL;
}

/* The fixture's write-back cache of a volume stream, when it keeps one:
 * the flush writes its dirty pages, the purge drops its pages. */
NTSTATUS (*HarnessVolumeCacheFlush)(PSECTION_OBJECT_POINTERS SectionObjectPointer, PLARGE_INTEGER FileOffset,
                                    ULONG Length, PBOOLEAN Handled);
VOID (*HarnessVolumeCachePurge)(PSECTION_OBJECT_POINTERS SectionObjectPointer, PLARGE_INTEGER FileOffset,
                                ULONG Length);

VOID NTAPI CcFlushCache(PSECTION_OBJECT_POINTERS SectionObjectPointer, PLARGE_INTEGER FileOffset,
                        ULONG Length, PIO_STATUS_BLOCK IoStatus)
{
    NTSTATUS Status = STATUS_SUCCESS;
    BOOLEAN Handled = FALSE;

    if (HarnessVolumeCacheFlush != NULL)
        Status = HarnessVolumeCacheFlush(SectionObjectPointer, FileOffset, Length, &Handled);
    if (IoStatus)
    {
        IoStatus->Status = Status;
        IoStatus->Information = Length;
    }
}

BOOLEAN NTAPI CcPurgeCacheSection(PSECTION_OBJECT_POINTERS SectionObjectPointer, PLARGE_INTEGER FileOffset,
                                  ULONG Length, BOOLEAN UninitializeCacheMaps)
{
    (void)UninitializeCacheMaps;
    if (HarnessVolumeCachePurge != NULL)
        HarnessVolumeCachePurge(SectionObjectPointer, FileOffset, Length);
    return TRUE;
}

/* A paging read or write of whole pages, as Mm sends to fill or flush a
 * cache page. */
static NTSTATUS
PagingIo(PFILE_OBJECT FileObject, UCHAR Major, LONGLONG Offset, PUCHAR Buffer, ULONG Length, PULONG_PTR Done)
{
    PDEVICE_OBJECT Device = IoGetRelatedDeviceObject(FileObject);
    PIRP Irp = IoAllocateIrp(Device->StackSize, FALSE);
    PIO_STACK_LOCATION Next;
    NTSTATUS Status;

    Irp->Flags = IRP_PAGING_IO | IRP_NOCACHE | IRP_SYNCHRONOUS_PAGING_IO;
    Irp->RequestorMode = KernelMode;
    Irp->Tail.Overlay.Thread = PsGetCurrentThread();
    Irp->Tail.Overlay.OriginalFileObject = FileObject;
    Irp->UserBuffer = Buffer;
    IoAllocateMdl(Buffer, Length, FALSE, FALSE, Irp);
    MmBuildMdlForNonPagedPool(Irp->MdlAddress);
    Next = IoGetNextIrpStackLocation(Irp);
    Next->MajorFunction = Major;
    Next->FileObject = FileObject;
    Next->Parameters.Read.Length = Length;
    Next->Parameters.Read.ByteOffset.QuadPart = Offset;
    Status = IofCallDriver(Device, Irp);
    if (!IoIrpCompleted(Irp))
    {
        fprintf(stderr, "ntfs_iomgr: paging I/O left pending\n");
        abort();
    }
    Status = Irp->IoStatus.Status;
    *Done = Irp->IoStatus.Information;
    HarnessForgetIrp(Irp);
    IoFreeMdl(Irp->MdlAddress);
    IoFreeIrp(Irp);
    return Status;
}

BOOLEAN NTAPI CcCopyRead(PFILE_OBJECT FileObject, PLARGE_INTEGER FileOffset, ULONG Length, BOOLEAN Wait,
                         PVOID Buffer, PIO_STATUS_BLOCK IoStatus)
{
    LONGLONG Start = FileOffset->QuadPart & ~(LONGLONG)(PAGE_SIZE - 1);
    ULONG Span = (ULONG)(ALIGN_UP_BY(FileOffset->QuadPart + Length, PAGE_SIZE) - Start);
    PUCHAR Pages = calloc(1, Span);
    ULONG_PTR Done = 0;
    NTSTATUS Status;

    (void)Wait;
    Status = PagingIo(FileObject, IRP_MJ_READ, Start, Pages, Span, &Done);
    if (Status == STATUS_END_OF_FILE)
        Status = STATUS_SUCCESS;           /* past the end reads as zeros */
    if (NT_SUCCESS(Status))
        memcpy(Buffer, Pages + (FileOffset->QuadPart - Start), Length);
    free(Pages);
    if (!NT_SUCCESS(Status))
        ExRaiseStatus(Status);
    IoStatus->Status = STATUS_SUCCESS;
    IoStatus->Information = Length;
    return TRUE;
}

BOOLEAN NTAPI CcCopyWrite(PFILE_OBJECT FileObject, PLARGE_INTEGER FileOffset, ULONG Length, BOOLEAN Wait,
                          PVOID Buffer)
{
    LONGLONG Start = FileOffset->QuadPart & ~(LONGLONG)(PAGE_SIZE - 1);
    ULONG Span = (ULONG)(ALIGN_UP_BY(FileOffset->QuadPart + Length, PAGE_SIZE) - Start);
    PUCHAR Pages = calloc(1, Span);
    ULONG_PTR Done = 0;
    NTSTATUS Status;

    (void)Wait;
    /* The pages around the change come from the file (zeros past it). */
    Status = PagingIo(FileObject, IRP_MJ_READ, Start, Pages, Span, &Done);
    if (Status == STATUS_END_OF_FILE)
        Status = STATUS_SUCCESS;
    if (NT_SUCCESS(Status))
    {
        memcpy(Pages + (FileOffset->QuadPart - Start), Buffer, Length);
        Status = PagingIo(FileObject, IRP_MJ_WRITE, Start, Pages, Span, &Done);
    }
    free(Pages);
    if (!NT_SUCCESS(Status))
        ExRaiseStatus(Status);
    return TRUE;
}

/* ======================================================================
 * FsRtl: byte-range locks and notification with nothing registered
 * ====================================================================== */
BOOLEAN NTAPI FsRtlFastCheckLockForRead(PFILE_LOCK FileLock, PLARGE_INTEGER FileOffset, PLARGE_INTEGER Length,
                                        ULONG Key, PFILE_OBJECT FileObject, PVOID Process)
{
    (void)FileLock; (void)FileOffset; (void)Length; (void)Key; (void)FileObject; (void)Process;
    return TRUE;
}

BOOLEAN NTAPI FsRtlFastCheckLockForWrite(PFILE_LOCK FileLock, PLARGE_INTEGER FileOffset, PLARGE_INTEGER Length,
                                         ULONG Key, PFILE_OBJECT FileObject, PVOID Process)
{
    (void)FileLock; (void)FileOffset; (void)Length; (void)Key; (void)FileObject; (void)Process;
    return TRUE;
}

NTSTATUS NTAPI FsRtlFastUnlockAll(PFILE_LOCK FileLock, PFILE_OBJECT FileObject, PEPROCESS Process, PVOID Context)
{
    (void)FileLock; (void)FileObject; (void)Process; (void)Context;
    return STATUS_SUCCESS;
}

VOID NTAPI FsRtlNotifyInitializeSync(PNOTIFY_SYNC *NotifySync)
{
    *NotifySync = calloc(1, 64);
}

VOID NTAPI FsRtlNotifyUninitializeSync(PNOTIFY_SYNC *NotifySync)
{
    free(*NotifySync);
    *NotifySync = NULL;
}

VOID NTAPI FsRtlNotifyFullReportChange(PNOTIFY_SYNC NotifySync, PLIST_ENTRY NotifyList, PSTRING FullTargetName,
                                       USHORT TargetNameOffset, PSTRING StreamName, PSTRING NormalizedParentName,
                                       ULONG FilterMatch, ULONG Action, PVOID TargetContext)
{
    (void)NotifySync; (void)FullTargetName; (void)TargetNameOffset; (void)StreamName;
    (void)NormalizedParentName; (void)FilterMatch; (void)Action; (void)TargetContext;
    if (!IsListEmpty(NotifyList))
    {
        fprintf(stderr, "ntfs_iomgr: change report with a watcher registered\n");
        abort();
    }
}

VOID NTAPI FsRtlNotifyCleanup(PNOTIFY_SYNC NotifySync, PLIST_ENTRY NotifyList, PVOID FsContext)
{
    (void)NotifySync; (void)FsContext;
    ASSERT(IsListEmpty(NotifyList));
}

VOID NTAPI FsRtlNotifyCleanupAll(PNOTIFY_SYNC NotifySync, PLIST_ENTRY NotifyList)
{
    (void)NotifySync;
    ASSERT(IsListEmpty(NotifyList));
}

NTSTATUS NTAPI FsRtlNotifyVolumeEvent(PFILE_OBJECT FileObject, ULONG EventCode)
{
    (void)FileObject; (void)EventCode;
    return STATUS_SUCCESS;
}

/* ======================================================================
 * Registry: the NTFS service key's write-support value
 * ====================================================================== */
BOOLEAN NtfsFixtureRegistryWriteSupport(VOID) __attribute__((weak));

NTSTATUS NTAPI ZwOpenKey(PHANDLE KeyHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes)
{
    (void)DesiredAccess; (void)ObjectAttributes;
    *KeyHandle = (HANDLE)(ULONG_PTR)0x4B4559;   /* 'KEY' */
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI ZwQueryValueKey(HANDLE KeyHandle, PUNICODE_STRING ValueName,
                               KEY_VALUE_INFORMATION_CLASS KeyValueInformationClass,
                               PVOID KeyValueInformation, ULONG Length, PULONG ResultLength)
{
    static const WCHAR WriteSupport[] = L"MyDataDoesNotMatterSoEnableExperimentalWriteSupportForEveryNTFSVolume";
    PKEY_VALUE_PARTIAL_INFORMATION Info = KeyValueInformation;
    ULONG Needed = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG);

    (void)KeyHandle;
    if (KeyValueInformationClass != KeyValuePartialInformation ||
        ValueName->Length != sizeof(WriteSupport) - sizeof(WCHAR) ||
        memcmp(ValueName->Buffer, WriteSupport, ValueName->Length) != 0 ||
        NtfsFixtureRegistryWriteSupport == NULL || !NtfsFixtureRegistryWriteSupport())
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *ResultLength = Needed;
    if (Length < Needed)
        return STATUS_BUFFER_TOO_SMALL;
    Info->TitleIndex = 0;
    Info->Type = REG_DWORD;
    Info->DataLength = sizeof(ULONG);
    *(PULONG)Info->Data = 1;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI ZwClose(HANDLE Handle)
{
    (void)Handle;
    return STATUS_SUCCESS;
}

/* No value is set: optional ones keep their defaults, required ones fail. */
NTSTATUS NTAPI RtlQueryRegistryValues(ULONG RelativeTo, PCWSTR Path, PRTL_QUERY_REGISTRY_TABLE QueryTable,
                                      PVOID Context, PVOID Environment)
{
    (void)RelativeTo; (void)Path; (void)Context; (void)Environment;
    for (; QueryTable->QueryRoutine != NULL || QueryTable->Name != NULL; QueryTable++)
        if (QueryTable->Flags & RTL_QUERY_REGISTRY_REQUIRED)
            return STATUS_OBJECT_NAME_NOT_FOUND;
    return STATUS_SUCCESS;
}

/* ======================================================================
 * Security reference monitor
 * ====================================================================== */
static struct { ULONG Marker; } HarnessToken = { 0x4E4B4F54 };   /* 'TOKN' */

PACCESS_TOKEN NTAPI PsReferencePrimaryToken(PEPROCESS Process)
{
    (void)Process;
    return &HarnessToken;
}

PACCESS_TOKEN NTAPI PsReferenceImpersonationToken(PETHREAD Thread, PBOOLEAN CopyOnOpen, PBOOLEAN EffectiveOnly,
                                                  PSECURITY_IMPERSONATION_LEVEL ImpersonationLevel)
{
    (void)Thread; (void)CopyOnOpen; (void)EffectiveOnly; (void)ImpersonationLevel;
    return NULL;
}

VOID NTAPI SeCaptureSubjectContext(PSECURITY_SUBJECT_CONTEXT SubjectContext)
{
    SubjectContext->ClientToken = NULL;
    SubjectContext->ImpersonationLevel = SecurityAnonymous;
    SubjectContext->PrimaryToken = &HarnessToken;
    SubjectContext->ProcessAuditId = (PVOID)(ULONG_PTR)4;
}

VOID NTAPI SeLockSubjectContext(PSECURITY_SUBJECT_CONTEXT SubjectContext) { (void)SubjectContext; }
VOID NTAPI SeUnlockSubjectContext(PSECURITY_SUBJECT_CONTEXT SubjectContext) { (void)SubjectContext; }
VOID NTAPI SeReleaseSubjectContext(PSECURITY_SUBJECT_CONTEXT SubjectContext) { (void)SubjectContext; }

/* The token's groups: SYSTEM (its user), Administrators (its owner and
 * primary group), Everyone, Authenticated Users. */
static BOOLEAN
TokenHasSid(PSID Sid)
{
    return RtlEqualSid(Sid, SeExports->SeLocalSystemSid) || RtlEqualSid(Sid, SeExports->SeAliasAdminsSid) ||
           RtlEqualSid(Sid, SeExports->SeWorldSid) || RtlEqualSid(Sid, SeExports->SeAuthenticatedUsersSid);
}

BOOLEAN NTAPI SeSinglePrivilegeCheck(LUID PrivilegeValue, KPROCESSOR_MODE PreviousMode)
{
    (void)PrivilegeValue; (void)PreviousMode;
    return TRUE;   /* SYSTEM holds every privilege */
}

NTSTATUS NTAPI SeAppendPrivileges(PACCESS_STATE AccessState, PPRIVILEGE_SET Privileges)
{
    (void)AccessState; (void)Privileges;
    return STATUS_SUCCESS;
}

VOID NTAPI SeFreePrivileges(PPRIVILEGE_SET Privileges)
{
    free(Privileges);
}

/* SeAccessCheck: kernel mode gets what it asks for; user mode is checked
 * against the DACL (no DACL: everything; owner: READ_CONTROL | WRITE_DAC). */
BOOLEAN NTAPI SeAccessCheck(PSECURITY_DESCRIPTOR SecurityDescriptor, PSECURITY_SUBJECT_CONTEXT SubjectSecurityContext,
                            BOOLEAN SubjectContextLocked, ACCESS_MASK DesiredAccess, ACCESS_MASK PreviouslyGrantedAccess,
                            PPRIVILEGE_SET *Privileges, PGENERIC_MAPPING GenericMapping, KPROCESSOR_MODE AccessMode,
                            PACCESS_MASK GrantedAccess, NTSTATUS *AccessStatus)
{
    BOOLEAN Present = FALSE, Defaulted = FALSE;
    PACL Dacl = NULL;
    PSID Owner = NULL;
    ACCESS_MASK Wanted, Allowed = 0, Denied = 0, All = GenericMapping->GenericAll | ACCESS_SYSTEM_SECURITY;
    ULONG i;

    (void)SubjectSecurityContext; (void)SubjectContextLocked;
    if (Privileges)
        *Privileges = NULL;
    RtlMapGenericMask(&DesiredAccess, GenericMapping);
    Wanted = DesiredAccess;
    if (AccessMode == KernelMode)
    {
        *GrantedAccess = PreviouslyGrantedAccess | ((Wanted & MAXIMUM_ALLOWED) ? All : 0) | (Wanted & ~MAXIMUM_ALLOWED);
        *AccessStatus = STATUS_SUCCESS;
        return TRUE;
    }
    if (SecurityDescriptor == NULL)
    {
        *AccessStatus = STATUS_ACCESS_DENIED;
        *GrantedAccess = 0;
        return FALSE;
    }
    RtlGetDaclSecurityDescriptor(SecurityDescriptor, &Present, &Dacl, &Defaulted);
    RtlGetOwnerSecurityDescriptor(SecurityDescriptor, &Owner, &Defaulted);
    if (!Present || Dacl == NULL)
        Allowed = All;
    else
    {
        for (i = 0; i < Dacl->AceCount; i++)
        {
            PACE_HEADER Ace;
            ACCESS_MASK Mask;
            if (!NT_SUCCESS(RtlGetAce(Dacl, i, (PVOID *)&Ace)) || (Ace->AceFlags & INHERIT_ONLY_ACE))
                continue;
            if (Ace->AceType != ACCESS_ALLOWED_ACE_TYPE && Ace->AceType != ACCESS_DENIED_ACE_TYPE)
                continue;
            if (!TokenHasSid((PSID)&((PACCESS_ALLOWED_ACE)Ace)->SidStart))
                continue;
            Mask = ((PACCESS_ALLOWED_ACE)Ace)->Mask;
            RtlMapGenericMask(&Mask, GenericMapping);
            if (Ace->AceType == ACCESS_DENIED_ACE_TYPE)
                Denied |= Mask & ~Allowed;
            else
                Allowed |= Mask & ~Denied;
        }
    }
    if (Owner && TokenHasSid(Owner))
        Allowed |= (READ_CONTROL | WRITE_DAC) & ~Denied;
    Allowed |= PreviouslyGrantedAccess;
    if (Wanted & MAXIMUM_ALLOWED)
        Wanted = (Wanted & ~MAXIMUM_ALLOWED) | Allowed;
    if ((Wanted & Allowed) != Wanted || ((Wanted & ~MAXIMUM_ALLOWED) == 0 && Allowed == 0))
    {
        *GrantedAccess = 0;
        *AccessStatus = STATUS_ACCESS_DENIED;
        return FALSE;
    }
    *GrantedAccess = Wanted | PreviouslyGrantedAccess;
    *AccessStatus = STATUS_SUCCESS;
    return TRUE;
}

/* ---- descriptors ------------------------------------------------------ */

typedef struct _SD_PARTS
{
    PSID Owner, Group;
    PACL Dacl, Sacl;
    USHORT Control;
} SD_PARTS;

static VOID
GetParts(PSECURITY_DESCRIPTOR Sd, SD_PARTS *P)
{
    BOOLEAN Present, Defaulted;
    SECURITY_DESCRIPTOR_CONTROL Control = 0;
    ULONG Revision;

    memset(P, 0, sizeof(*P));
    if (Sd == NULL)
        return;
    RtlGetControlSecurityDescriptor(Sd, &Control, &Revision);
    P->Control = Control;
    RtlGetOwnerSecurityDescriptor(Sd, &P->Owner, &Defaulted);
    RtlGetGroupSecurityDescriptor(Sd, &P->Group, &Defaulted);
    Present = FALSE;
    RtlGetDaclSecurityDescriptor(Sd, &Present, &P->Dacl, &Defaulted);
    if (!Present)
        P->Dacl = NULL;
    Present = FALSE;
    RtlGetSaclSecurityDescriptor(Sd, &Present, &P->Sacl, &Defaulted);
    if (!Present)
        P->Sacl = NULL;
}

/* A self-relative descriptor of the parts selected: owner, group, SACL,
 * DACL in that order.  Control carries the present/inherit bits of what is
 * there.  Returns the size (and fills Out when it fits in OutLength). */
static ULONG
Serialize(const SD_PARTS *P, BOOLEAN DaclPresent, BOOLEAN SaclPresent, USHORT ExtraControl, PUCHAR Out, ULONG OutLength)
{
    ULONG OwnerLen = P->Owner ? RtlLengthSid(P->Owner) : 0;
    ULONG GroupLen = P->Group ? RtlLengthSid(P->Group) : 0;
    ULONG DaclLen = (DaclPresent && P->Dacl) ? P->Dacl->AclSize : 0;
    ULONG SaclLen = (SaclPresent && P->Sacl) ? P->Sacl->AclSize : 0;
    ULONG Size = sizeof(SECURITY_DESCRIPTOR_RELATIVE) + OwnerLen + GroupLen + DaclLen + SaclLen;
    PISECURITY_DESCRIPTOR_RELATIVE Rel = (PVOID)Out;
    ULONG Off = sizeof(SECURITY_DESCRIPTOR_RELATIVE);

    if (Out == NULL || OutLength < Size)
        return Size;
    memset(Rel, 0, sizeof(*Rel));
    Rel->Revision = SECURITY_DESCRIPTOR_REVISION;
    Rel->Control = SE_SELF_RELATIVE | ExtraControl | (DaclPresent ? SE_DACL_PRESENT : 0) |
                   (SaclPresent ? SE_SACL_PRESENT : 0);
    if (OwnerLen) { Rel->Owner = Off; memcpy(Out + Off, P->Owner, OwnerLen); Off += OwnerLen; }
    if (GroupLen) { Rel->Group = Off; memcpy(Out + Off, P->Group, GroupLen); Off += GroupLen; }
    if (SaclLen) { Rel->Sacl = Off; memcpy(Out + Off, P->Sacl, SaclLen); Off += SaclLen; }
    if (DaclLen) { Rel->Dacl = Off; memcpy(Out + Off, P->Dacl, DaclLen); Off += DaclLen; }
    return Size;
}

static PSECURITY_DESCRIPTOR
SerializeAlloc(const SD_PARTS *P, BOOLEAN DaclPresent, BOOLEAN SaclPresent, USHORT ExtraControl)
{
    ULONG Size = Serialize(P, DaclPresent, SaclPresent, ExtraControl, NULL, 0);
    PUCHAR Out = ExAllocatePoolWithTag(PagedPool, Size, 'dSeS');
    Serialize(P, DaclPresent, SaclPresent, ExtraControl, Out, Size);
    return Out;
}

NTSTATUS NTAPI SeQuerySecurityDescriptorInfo(PSECURITY_INFORMATION SecurityInformation,
                                             PSECURITY_DESCRIPTOR SecurityDescriptor, PULONG Length,
                                             PSECURITY_DESCRIPTOR *ObjectsSecurityDescriptor)
{
    SD_PARTS P, Sel;
    ULONG Size;
    USHORT Extra = 0;

    GetParts(*ObjectsSecurityDescriptor, &P);
    memset(&Sel, 0, sizeof(Sel));
    if (*SecurityInformation & OWNER_SECURITY_INFORMATION) { Sel.Owner = P.Owner; Extra |= P.Control & SE_OWNER_DEFAULTED; }
    if (*SecurityInformation & GROUP_SECURITY_INFORMATION) { Sel.Group = P.Group; Extra |= P.Control & SE_GROUP_DEFAULTED; }
    if (*SecurityInformation & DACL_SECURITY_INFORMATION)
    {
        Sel.Dacl = P.Dacl;
        Extra |= P.Control & (SE_DACL_DEFAULTED | SE_DACL_AUTO_INHERITED | SE_DACL_PROTECTED);
    }
    if (*SecurityInformation & SACL_SECURITY_INFORMATION)
    {
        Sel.Sacl = P.Sacl;
        Extra |= P.Control & (SE_SACL_DEFAULTED | SE_SACL_AUTO_INHERITED | SE_SACL_PROTECTED);
    }
    Size = Serialize(&Sel, (*SecurityInformation & DACL_SECURITY_INFORMATION) && (P.Control & SE_DACL_PRESENT),
                     (*SecurityInformation & SACL_SECURITY_INFORMATION) && (P.Control & SE_SACL_PRESENT),
                     Extra, SecurityDescriptor, *Length);
    if (Size > *Length)
    {
        *Length = Size;
        return STATUS_BUFFER_TOO_SMALL;
    }
    *Length = Size;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI SeSetSecurityDescriptorInfo(PVOID Object, PSECURITY_INFORMATION SecurityInformation,
                                           PSECURITY_DESCRIPTOR ModificationDescriptor,
                                           PSECURITY_DESCRIPTOR *ObjectsSecurityDescriptor, POOL_TYPE PoolType,
                                           PGENERIC_MAPPING GenericMapping)
{
    SD_PARTS Old, Mod, New;
    BOOLEAN DaclPresent, SaclPresent;
    USHORT Extra = 0;

    (void)Object; (void)PoolType; (void)GenericMapping;
    GetParts(*ObjectsSecurityDescriptor, &Old);
    GetParts(ModificationDescriptor, &Mod);
    New = Old;
    DaclPresent = (Old.Control & SE_DACL_PRESENT) != 0;
    SaclPresent = (Old.Control & SE_SACL_PRESENT) != 0;
    Extra = Old.Control & (SE_OWNER_DEFAULTED | SE_GROUP_DEFAULTED | SE_DACL_DEFAULTED | SE_SACL_DEFAULTED |
                           SE_DACL_AUTO_INHERITED | SE_SACL_AUTO_INHERITED | SE_DACL_PROTECTED | SE_SACL_PROTECTED);
    if (*SecurityInformation & OWNER_SECURITY_INFORMATION)
    {
        if (Mod.Owner == NULL)
            return STATUS_INVALID_OWNER;
        New.Owner = Mod.Owner;
        Extra &= ~SE_OWNER_DEFAULTED;
    }
    if (*SecurityInformation & GROUP_SECURITY_INFORMATION)
    {
        if (Mod.Group == NULL)
            return STATUS_INVALID_PRIMARY_GROUP;
        New.Group = Mod.Group;
        Extra &= ~SE_GROUP_DEFAULTED;
    }
    if (*SecurityInformation & DACL_SECURITY_INFORMATION)
    {
        New.Dacl = Mod.Dacl;
        DaclPresent = (Mod.Control & SE_DACL_PRESENT) != 0;
        Extra = (Extra & ~(SE_DACL_DEFAULTED | SE_DACL_AUTO_INHERITED | SE_DACL_PROTECTED)) |
                (Mod.Control & (SE_DACL_AUTO_INHERITED | SE_DACL_PROTECTED));
    }
    if (*SecurityInformation & SACL_SECURITY_INFORMATION)
    {
        New.Sacl = Mod.Sacl;
        SaclPresent = (Mod.Control & SE_SACL_PRESENT) != 0;
        Extra = (Extra & ~(SE_SACL_DEFAULTED | SE_SACL_AUTO_INHERITED | SE_SACL_PROTECTED)) |
                (Mod.Control & (SE_SACL_AUTO_INHERITED | SE_SACL_PROTECTED));
    }
    *ObjectsSecurityDescriptor = SerializeAlloc(&New, DaclPresent, SaclPresent, Extra);
    return STATUS_SUCCESS;
}

/* The ACEs a new object inherits from its parent's DACL. */
static PACL
InheritAcl(PACL Parent, BOOLEAN IsDirectory, PSID Owner, PSID Group, PGENERIC_MAPPING Mapping)
{
    PACL Acl;
    ULONG i, Size = sizeof(ACL);

    if (Parent == NULL)
        return NULL;
    for (i = 0; i < Parent->AceCount; i++)
    {
        PACE_HEADER Ace;
        if (NT_SUCCESS(RtlGetAce(Parent, i, (PVOID *)&Ace)))
            Size += Ace->AceSize + 2 * SECURITY_MAX_SID_SIZE;
    }
    Acl = calloc(1, Size);
    RtlCreateAcl(Acl, Size, ACL_REVISION);
    for (i = 0; i < Parent->AceCount; i++)
    {
        PACCESS_ALLOWED_ACE Ace;
        UCHAR Flags;
        PSID Sid;
        ACCESS_MASK Mask;

        if (!NT_SUCCESS(RtlGetAce(Parent, i, (PVOID *)&Ace)))
            continue;
        if (Ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE && Ace->Header.AceType != ACCESS_DENIED_ACE_TYPE)
            continue;
        Flags = Ace->Header.AceFlags;
        if (!(Flags & (IsDirectory ? (CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE) : OBJECT_INHERIT_ACE)))
            continue;
        Sid = (PSID)&Ace->SidStart;
        if (RtlEqualSid(Sid, SeExports->SeCreatorOwnerSid))
            Sid = Owner;
        else if (RtlEqualSid(Sid, SeExports->SeCreatorGroupSid))
            Sid = Group;
        Mask = Ace->Mask;
        RtlMapGenericMask(&Mask, Mapping);
        if (!IsDirectory || (Flags & NO_PROPAGATE_INHERIT_ACE) || !(Flags & CONTAINER_INHERIT_ACE))
            Flags = 0;
        else
            Flags &= ~INHERIT_ONLY_ACE;
        Flags |= INHERITED_ACE;
        if (Ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE)
            RtlAddAccessAllowedAceEx(Acl, ACL_REVISION, Flags & ~(SUCCESSFUL_ACCESS_ACE_FLAG | FAILED_ACCESS_ACE_FLAG),
                                     Mask, Sid);
        else
            RtlAddAccessDeniedAceEx(Acl, ACL_REVISION, Flags & ~(SUCCESSFUL_ACCESS_ACE_FLAG | FAILED_ACCESS_ACE_FLAG),
                                    Mask, Sid);
    }
    return Acl;
}

NTSTATUS NTAPI SeAssignSecurityEx(PSECURITY_DESCRIPTOR ParentDescriptor, PSECURITY_DESCRIPTOR ExplicitDescriptor,
                                  PSECURITY_DESCRIPTOR *NewDescriptor, GUID *ObjectType, BOOLEAN IsDirectoryObject,
                                  ULONG AutoInheritFlags, PSECURITY_SUBJECT_CONTEXT SubjectContext,
                                  PGENERIC_MAPPING GenericMapping, POOL_TYPE PoolType)
{
    SD_PARTS Parent, Explicit, New;
    PACL Inherited = NULL, Default = NULL;
    BOOLEAN DaclPresent = TRUE;
    USHORT Extra = 0;

    (void)ObjectType; (void)SubjectContext; (void)PoolType;
    GetParts(ParentDescriptor, &Parent);
    GetParts(ExplicitDescriptor, &Explicit);
    memset(&New, 0, sizeof(New));
    New.Owner = Explicit.Owner ? Explicit.Owner : SeExports->SeAliasAdminsSid;
    New.Group = Explicit.Group ? Explicit.Group : SeExports->SeAliasAdminsSid;
    if (ExplicitDescriptor && (Explicit.Control & SE_DACL_PRESENT) &&
        (!(Explicit.Control & SE_DACL_DEFAULTED) || Parent.Dacl == NULL))
    {
        New.Dacl = Explicit.Dacl;
        DaclPresent = TRUE;
        Extra |= Explicit.Control & SE_DACL_PROTECTED;
    }
    else if (Parent.Dacl != NULL &&
             (Inherited = InheritAcl(Parent.Dacl, IsDirectoryObject, New.Owner, New.Group, GenericMapping)) &&
             Inherited->AceCount != 0)
    {
        New.Dacl = Inherited;
        if (AutoInheritFlags & SEF_DACL_AUTO_INHERIT)
            Extra |= SE_DACL_AUTO_INHERITED;
    }
    else
    {
        /* The token's default DACL: SYSTEM and Administrators, all access. */
        ULONG Size = sizeof(ACL) + 2 * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE);
        Default = calloc(1, Size);
        RtlCreateAcl(Default, Size, ACL_REVISION);
        RtlAddAccessAllowedAce(Default, ACL_REVISION, GenericMapping->GenericAll, SeExports->SeLocalSystemSid);
        RtlAddAccessAllowedAce(Default, ACL_REVISION, GenericMapping->GenericAll, SeExports->SeAliasAdminsSid);
        New.Dacl = Default;
    }
    if (ExplicitDescriptor && (Explicit.Control & SE_SACL_PRESENT))
        New.Sacl = Explicit.Sacl;
    *NewDescriptor = SerializeAlloc(&New, DaclPresent, New.Sacl != NULL, Extra);
    free(Inherited);
    free(Default);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI SeAssignSecurity(PSECURITY_DESCRIPTOR ParentDescriptor, PSECURITY_DESCRIPTOR ExplicitDescriptor,
                                PSECURITY_DESCRIPTOR *NewDescriptor, BOOLEAN IsDirectoryObject,
                                PSECURITY_SUBJECT_CONTEXT SubjectContext, PGENERIC_MAPPING GenericMapping,
                                POOL_TYPE PoolType)
{
    return SeAssignSecurityEx(ParentDescriptor, ExplicitDescriptor, NewDescriptor, NULL, IsDirectoryObject, 0,
                              SubjectContext, GenericMapping, PoolType);
}

NTSTATUS NTAPI SeDeassignSecurity(PSECURITY_DESCRIPTOR *SecurityDescriptor)
{
    if (*SecurityDescriptor)
        ExFreePoolWithTag(*SecurityDescriptor, 'dSeS');
    *SecurityDescriptor = NULL;
    return STATUS_SUCCESS;
}

/* ======================================================================
 * Fixture entry points: file objects as the I/O manager makes them
 * ====================================================================== */

/* An unopened file object for IRP_MJ_CREATE on the volume of StorageDevice. */
PFILE_OBJECT
IoCreateFileObjectForFixture(PDEVICE_OBJECT StorageDevice, PVPB Vpb, PFILE_OBJECT Related)
{
    PFILE_OBJECT FileObject = calloc(1, sizeof(FILE_OBJECT));

    FileObject->Type = IO_TYPE_FILE;
    FileObject->Size = sizeof(FILE_OBJECT);
    FileObject->DeviceObject = StorageDevice;
    FileObject->Vpb = Vpb;
    FileObject->RelatedFileObject = Related;
    KeInitializeEvent(&FileObject->Event, SynchronizationEvent, FALSE);
    KeInitializeEvent(&FileObject->Lock, SynchronizationEvent, FALSE);
    return FileObject;
}

/* A create that failed: the object never reached the file system's hands. */
VOID
IoDeleteFileObjectForFixture(PFILE_OBJECT FileObject)
{
    ExFreePoolWithTag(FileObject->FileName.Buffer, 'xifN');
    free(FileObject);
}

/* A create that succeeded: the object manager now owns the object. */
VOID
IoOpenedFileObjectForFixture(PFILE_OBJECT FileObject)
{
    HarnessRegisterFileObject(FileObject);
}

/* The handle closed (after IRP_MJ_CLEANUP): the handle's reference goes. */
VOID
IoDereferenceFileObjectForFixture(PFILE_OBJECT FileObject)
{
    ForgetHandles(FileObject);
    ObfDereferenceObject(FileObject);
}

PACCESS_STATE
SeCreateAccessStateForFixture(ACCESS_MASK DesiredAccess)
{
    PACCESS_STATE AccessState = calloc(1, sizeof(ACCESS_STATE));

    RtlMapGenericMask(&DesiredAccess, IoGetFileObjectGenericMapping());
    AccessState->OriginalDesiredAccess = DesiredAccess;
    AccessState->RemainingDesiredAccess = DesiredAccess;
    AccessState->PreviouslyGrantedAccess = 0;
    SeCaptureSubjectContext(&AccessState->SubjectSecurityContext);
    return AccessState;
}

VOID
SeDeleteAccessStateForFixture(PACCESS_STATE AccessState)
{
    free(AccessState);
}

/* IRP_MJ_CLOSE for a file object whose last reference went. */
static VOID
SendClose(PFILE_OBJECT FileObject)
{
    PDEVICE_OBJECT Device = IoGetRelatedDeviceObject(FileObject);
    PIRP Irp = IoAllocateIrp(Device->StackSize, FALSE);
    PIO_STACK_LOCATION Next;

    ForgetHandles(FileObject);
    Irp->Flags = IRP_CLOSE_OPERATION | IRP_SYNCHRONOUS_API;
    Irp->RequestorMode = KernelMode;
    Irp->Tail.Overlay.Thread = PsGetCurrentThread();
    Irp->Tail.Overlay.OriginalFileObject = FileObject;
    Next = IoGetNextIrpStackLocation(Irp);
    Next->MajorFunction = IRP_MJ_CLOSE;
    Next->FileObject = FileObject;
    IofCallDriver(Device, Irp);
    if (!IoIrpCompleted(Irp))
    {
        fprintf(stderr, "ntfs_iomgr: IRP_MJ_CLOSE left pending\n");
        abort();
    }
    HarnessForgetIrp(Irp);
    IoFreeIrp(Irp);
    if (FileObject->FileName.Buffer)
        ExFreePoolWithTag(FileObject->FileName.Buffer, 'xifN');
    free(FileObject);
}
