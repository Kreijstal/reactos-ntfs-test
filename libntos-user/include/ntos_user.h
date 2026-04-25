#ifndef _NTOS_USER_H_
#define _NTOS_USER_H_

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t UCHAR, BOOLEAN;
typedef uint16_t USHORT, WCHAR;
typedef uint32_t ULONG;
typedef int16_t CSHORT;
typedef int8_t CCHAR;
typedef int32_t LONG, NTSTATUS;
typedef uint64_t ULONGLONG;
typedef int64_t LONGLONG;
typedef uintptr_t ULONG_PTR;
typedef void *PVOID;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)

#define STATUS_SUCCESS ((NTSTATUS)0x00000000)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001)
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xC0000002)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000D)
#define STATUS_NO_MEMORY ((NTSTATUS)0xC0000017)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)

#if defined(__x86_64__)
#define NTAPI __attribute__((ms_abi))
#else
#define NTAPI
#endif
#define IN
#define OUT
#define OPTIONAL

typedef enum _POOL_TYPE {
    NonPagedPool = 0,
    PagedPool = 1
} POOL_TYPE;

PVOID NTAPI ExAllocatePoolWithTag(POOL_TYPE PoolType, size_t NumberOfBytes, ULONG Tag);
void NTAPI ExFreePoolWithTag(PVOID P, ULONG Tag);
void NTAPI ExFreePool(PVOID P);
size_t NTAPI NtosUserPoolOutstandingAllocations(void);
size_t NTAPI NtosUserPoolOutstandingBytes(void);

typedef enum _EVENT_TYPE {
    NotificationEvent = 0,
    SynchronizationEvent = 1
} EVENT_TYPE;

typedef enum _KWAIT_REASON {
    Executive = 0
} KWAIT_REASON;

typedef enum _MODE {
    KernelMode = 0,
    UserMode = 1
} MODE;

typedef struct _LARGE_INTEGER {
    LONGLONG QuadPart;
} LARGE_INTEGER, *PLARGE_INTEGER;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    WCHAR *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

/* Tag-discriminated dispatcher object so KeWaitForSingleObject can route
 * to the right backend (KEVENT vs KSEMAPHORE) without callers having to
 * use a separate wait routine per object type. The real kernel routes
 * via DISPATCHER_HEADER::Type; we keep a parallel tag with the same
 * intent. */
typedef enum _KOBJECT_TAG {
    KObjectTagEvent = 0,
    KObjectTagSemaphore = 1
} KOBJECT_TAG;

typedef struct _KEVENT {
    KOBJECT_TAG Tag;
    pthread_mutex_t Mutex;
    pthread_cond_t Cond;
    EVENT_TYPE Type;
    BOOLEAN Signaled;
} KEVENT, *PKEVENT;

/* KSEMAPHORE: counted wait object. KeWaitForSingleObject decrements
 * Count by one and returns once Count > 0. KeReleaseSemaphore increments
 * by Adjustment and wakes that many waiters; the previous count is
 * returned. Limit caps the maximum count, matching the kernel's
 * STATUS_SEMAPHORE_LIMIT_EXCEEDED contract. */
typedef struct _KSEMAPHORE {
    KOBJECT_TAG Tag;
    pthread_mutex_t Mutex;
    pthread_cond_t Cond;
    LONG Count;
    LONG Limit;
} KSEMAPHORE, *PKSEMAPHORE;

void NTAPI KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State);
LONG NTAPI KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait);
void NTAPI KeClearEvent(PKEVENT Event);
LONG NTAPI KeResetEvent(PKEVENT Event);

void NTAPI KeInitializeSemaphore(PKSEMAPHORE Semaphore, LONG Count, LONG Limit);
LONG NTAPI KeReleaseSemaphore(PKSEMAPHORE Semaphore,
                              LONG Increment,
                              LONG Adjustment,
                              BOOLEAN Wait);

NTSTATUS NTAPI KeWaitForSingleObject(PVOID Object,
                                     KWAIT_REASON WaitReason,
                                     MODE WaitMode,
                                     BOOLEAN Alertable,
                                     PLARGE_INTEGER Timeout OPTIONAL);

typedef UCHAR KIRQL, *PKIRQL;
#define PASSIVE_LEVEL ((KIRQL)0)
#define APC_LEVEL ((KIRQL)1)
#define DISPATCH_LEVEL ((KIRQL)2)
/* SYNCH_LEVEL ranks above DISPATCH_LEVEL on every Microsoft IRQL ordering;
 * the absolute number differs (amd64=12, x86=27) but the harness only cares
 * about the relative order. */
#define SYNCH_LEVEL ((KIRQL)12)
#define HIGH_LEVEL ((KIRQL)31)

KIRQL NTAPI KeGetCurrentIrql(void);
void NTAPI KeRaiseIrql(KIRQL NewIrql, PKIRQL OldIrql);
void NTAPI KeLowerIrql(KIRQL NewIrql);

/* Queued spinlock primitives (KiAcquireApcLock* in ke_x.h is built on
 * these). Userspace backing: a pthread_mutex with the IRQL stash kept on
 * the caller's stack-resident KLOCK_QUEUE_HANDLE, exactly as the kernel
 * keeps the queue entry. */
typedef pthread_mutex_t KSPIN_LOCK, *PKSPIN_LOCK;

typedef struct _KLOCK_QUEUE_HANDLE {
    PKSPIN_LOCK Lock;
    KIRQL OldIrql;
} KLOCK_QUEUE_HANDLE, *PKLOCK_QUEUE_HANDLE;

void NTAPI KeInitializeSpinLock(PKSPIN_LOCK SpinLock);
void NTAPI KeAcquireInStackQueuedSpinLock(PKSPIN_LOCK SpinLock,
                                          PKLOCK_QUEUE_HANDLE Handle);
void NTAPI KeAcquireInStackQueuedSpinLockRaiseToSynch(PKSPIN_LOCK SpinLock,
                                                      PKLOCK_QUEUE_HANDLE Handle);
void NTAPI KeAcquireInStackQueuedSpinLockAtDpcLevel(PKSPIN_LOCK SpinLock,
                                                    PKLOCK_QUEUE_HANDLE Handle);
void NTAPI KeReleaseInStackQueuedSpinLock(PKLOCK_QUEUE_HANDLE Handle);

/* KTHREAD with two NTDDI-gated layouts.
 *
 * The point of carrying both layouts in userspace is to be able to
 * compile the same KiAcquireApcLock* macros against each — the kernel's
 * ke_x.h needs to be ported from ApcQueueLock (pre-WIN8) to ThreadLock
 * (WIN8+), and we want to validate both code paths here before flipping
 * the kernel.
 *
 * Fields trimmed to what the APC-lock harness actually uses; the rest of
 * a real KTHREAD (priority, scheduler links, etc.) is intentionally
 * absent — it isn't on the lock-sync critical path. */
#define NTOS_USER_NTDDI_WIN8 0x06020000
#ifndef NTOS_USER_NTDDI_VERSION
#define NTOS_USER_NTDDI_VERSION 0x05020400 /* default to NT 5.2 SP4 */
#endif

#define KAPC_FILL_SIZE 56

typedef struct _KAPC_STATE {
    /* Forward queue lists — opaque payload until phase C. The shape is
     * just two list heads + a process pointer + per-mode pending bits; we
     * carry the bytes so layouts test cleanly even before the real APC
     * dispatcher lands. */
    void *ApcListHead[2];
    void *Process;
    BOOLEAN KernelApcInProgress;
    BOOLEAN KernelApcPending;
    BOOLEAN UserApcPending;
} KAPC_STATE, *PKAPC_STATE;

/* Forward declarations needed for the suspend-mechanism fields; the
 * full KAPC type appears further down. */
struct _KAPC;

typedef struct _KTHREAD {
    /* Always-present fields, layout-stable across NTDDI versions for the
     * subset libntos-user models. */
    KSPIN_LOCK ThreadLock;
    KAPC_STATE ApcState;
    USHORT KernelApcDisable;
    USHORT SpecialApcDisable;
    /* Pre-WIN8 only: separate per-thread APC queue lock. The Win8 kernel
     * folded its callers onto ThreadLock; ke_x.h's KiAcquireApcLock*
     * macros are the only consumer that still names this field. */
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    KSPIN_LOCK ApcQueueLock;
#endif
    /* Suspend mechanism. Microsoft replaced the pre-Win8 KSEMAPHORE
     * (counting wait, multiple suspend calls each unblock by an explicit
     * KeReleaseSemaphore) with a NotificationEvent (binary signal/clear
     * — a single SetEvent releases all waiters regardless of suspend
     * depth). The harness carries both layouts so the kernel port can
     * be validated against either. See KipSuspend / KipResume below. */
#if (NTOS_USER_NTDDI_VERSION < NTOS_USER_NTDDI_WIN8)
    KSEMAPHORE SuspendSemaphore;
    struct _KAPC *SuspendApcSlot;       /* SuspendApc — embedded by name */
#else
    KEVENT SuspendEvent;
    struct _KAPC *SchedulerApcSlot;     /* SchedulerApc — embedded by name */
#endif
    LONG SuspendCount;
    /* Test-only bookkeeping — count of APCs delivered to this thread so
     * the harness can assert that all queued APCs ran exactly once. */
    LONG ApcsDelivered;
} KTHREAD, *PKTHREAD;

/* Initialise the suspend-mechanism pair appropriate for this NTDDI
 * layout. Idempotent — safe to call from KeRegisterCurrentThread. */
void NTAPI KipInitializeSuspend(PKTHREAD Thread);

/* Suspend / resume helpers that hide the layout difference from
 * callers. Semantic note (deliberately preserved, not papered over):
 *
 *   - Pre-WIN8 (KSEMAPHORE): each KipSuspend bumps the semaphore count
 *     by one; each KipResume decrements by one. Suspend depth is
 *     tracked implicitly by the semaphore.
 *
 *   - WIN8+ (KEVENT NotificationEvent): KipSuspend explicitly bumps
 *     SuspendCount and clears the event; KipResume decrements
 *     SuspendCount and, when it hits zero, signals the event a single
 *     time — that single signal releases all waiters, matching what
 *     Microsoft's Win8 KeSuspendThread/KeResumeThread does.
 *
 * The harness must observe both behaviours, not gloss over them. */
void NTAPI KipSuspend(PKTHREAD Target);
void NTAPI KipResume(PKTHREAD Target);
NTSTATUS NTAPI KipWaitWhileSuspended(PKTHREAD Self);

ULONG NTAPI KeSuspendThread(PKTHREAD Thread);
ULONG NTAPI KeResumeThread(PKTHREAD Thread);

/* Register the calling pthread as a "kernel thread" for the harness.
 * After this returns, KeGetCurrentThread() yields the supplied PKTHREAD,
 * and its lock fields are initialised. Each pthread that participates
 * in APC traffic must call this exactly once. */
void NTAPI KeRegisterCurrentThread(PKTHREAD Thread);
void NTAPI KeUnregisterCurrentThread(void);
PKTHREAD NTAPI KeGetCurrentThread(void);

/* APC primitives.
 *
 * KAPC carries the kernel routine the dispatcher will run plus the
 * normal/system arguments. KeInsertQueueApc adds it to the target
 * thread's ApcState queue under the appropriate per-thread lock; once
 * a queued APC's target thread reaches a drain point
 * (KiDispatchPendingApc), the kernel routine fires exactly once and the
 * thread's ApcsDelivered counter ticks.
 *
 * Layout subset: only the fields the lock-sync harness actually
 * inspects. KAPC_ENVIRONMENT is the field that selects
 * KAPC_STATE_ENVIRONMENT vs ATTACHED_ENVIRONMENT in the real kernel;
 * we always run in OriginalApcEnvironment for the harness. */
typedef enum _KAPC_ENVIRONMENT {
    OriginalApcEnvironment = 0,
    AttachedApcEnvironment = 1,
    CurrentApcEnvironment = 2,
    InsertApcEnvironment = 3
} KAPC_ENVIRONMENT;

typedef enum _KPROCESSOR_MODE {
    KernelProcessorMode = 0,
    UserProcessorMode = 1
} KPROCESSOR_MODE;

struct _KAPC;
typedef void (NTAPI *PKKERNEL_ROUTINE)(struct _KAPC *Apc,
                                       void **NormalRoutine,
                                       void **NormalContext,
                                       void **SystemArgument1,
                                       void **SystemArgument2);
typedef void (NTAPI *PKRUNDOWN_ROUTINE)(struct _KAPC *Apc);
typedef void (NTAPI *PKNORMAL_ROUTINE)(void *NormalContext,
                                       void *SystemArgument1,
                                       void *SystemArgument2);

typedef struct _KAPC {
    /* Singly-linked queue link, pushed onto KAPC_STATE::ApcListHead[mode]. */
    struct _KAPC *Next;
    PKTHREAD Thread;
    KAPC_ENVIRONMENT ApcStateIndex;
    KPROCESSOR_MODE ApcMode;
    BOOLEAN Inserted;
    PKKERNEL_ROUTINE KernelRoutine;
    PKRUNDOWN_ROUTINE RundownRoutine;
    PKNORMAL_ROUTINE NormalRoutine;
    void *NormalContext;
    void *SystemArgument1;
    void *SystemArgument2;
} KAPC, *PKAPC;

void NTAPI KeInitializeApc(PKAPC Apc,
                           PKTHREAD Thread,
                           KAPC_ENVIRONMENT Environment,
                           PKKERNEL_ROUTINE KernelRoutine,
                           PKRUNDOWN_ROUTINE RundownRoutine,
                           PKNORMAL_ROUTINE NormalRoutine,
                           KPROCESSOR_MODE ApcMode,
                           void *NormalContext);

BOOLEAN NTAPI KeInsertQueueApc(PKAPC Apc,
                               void *SystemArgument1,
                               void *SystemArgument2,
                               KPROCESSOR_MODE Mode);

/* Drain all pending kernel-mode APCs queued against the *current* thread.
 * In the real kernel this fires implicitly on IRQL drop / KiCheckForKernelApcDelivery;
 * the harness exposes it explicitly so tests can deterministically pin
 * delivery boundaries. Returns the number of APCs that ran. */
ULONG NTAPI KiDispatchPendingApc(KPROCESSOR_MODE Mode);

typedef struct _IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef struct _DRIVER_OBJECT DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct _DEVICE_OBJECT DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct _IRP IRP, *PIRP;
typedef struct _IO_STACK_LOCATION IO_STACK_LOCATION, *PIO_STACK_LOCATION;

typedef NTSTATUS (NTAPI *PDRIVER_DISPATCH)(PDEVICE_OBJECT DeviceObject, PIRP Irp);
typedef NTSTATUS (NTAPI *PIO_COMPLETION_ROUTINE)(PDEVICE_OBJECT DeviceObject,
                                                PIRP Irp,
                                                PVOID Context);
typedef void (NTAPI *PDRIVER_UNLOAD)(PDRIVER_OBJECT DriverObject);

#define IRP_MJ_CREATE 0x00
#define IRP_MJ_READ 0x03
#define IRP_MJ_WRITE 0x04
#define IRP_MJ_CLOSE 0x02
#define IRP_MJ_DEVICE_CONTROL 0x0E
#define IRP_MJ_MAXIMUM_FUNCTION 0x1B

#define SL_INVOKE_ON_SUCCESS 0x01
#define SL_INVOKE_ON_ERROR 0x02
#define SL_INVOKE_ON_CANCEL 0x04

struct _IO_STACK_LOCATION {
    UCHAR MajorFunction;
    UCHAR MinorFunction;
    UCHAR Control;
    PDEVICE_OBJECT DeviceObject;
    PIO_COMPLETION_ROUTINE CompletionRoutine;
    PVOID Context;
    union {
        struct {
            ULONG Length;
            LARGE_INTEGER ByteOffset;
        } Read;
        struct {
            ULONG Length;
            LARGE_INTEGER ByteOffset;
        } Write;
        struct {
            ULONG IoControlCode;
            ULONG InputBufferLength;
            ULONG OutputBufferLength;
        } DeviceIoControl;
    } Parameters;
};

struct _IRP {
    IO_STATUS_BLOCK IoStatus;
    PVOID AssociatedSystemBuffer;
    UCHAR StackCount;
    UCHAR CurrentLocation;
    PIO_STACK_LOCATION Stack;
};

struct _DEVICE_OBJECT {
    CSHORT Type;
    USHORT Size;
    LONG ReferenceCount;
    PDRIVER_OBJECT DriverObject;
    PDEVICE_OBJECT NextDevice;
    PDEVICE_OBJECT AttachedDevice;
    PIRP CurrentIrp;
    PVOID Timer;
    ULONG Flags;
    ULONG Characteristics;
    PVOID Vpb;
    PVOID DeviceExtension;
    ULONG DeviceType;
    CCHAR StackSize;
    union {
        uint8_t Queue[80];
    } Queue;
    ULONG AlignmentRequirement;
    uint8_t DeviceQueue[40];
    uint8_t Dpc[64];
    ULONG ActiveThreadCount;
    PVOID SecurityDescriptor;
    uint8_t DeviceLock[56];
    USHORT SectorSize;
    USHORT Spare1;
    PVOID DeviceObjectExtension;
    PVOID Reserved;
};

struct _DRIVER_OBJECT {
    CSHORT Type;
    CSHORT Size;
    PDEVICE_OBJECT DeviceObject;
    ULONG Flags;
    PVOID DriverStart;
    ULONG DriverSize;
    PVOID DriverSection;
    PVOID DriverExtension;
    UNICODE_STRING DriverName;
    PUNICODE_STRING HardwareDatabase;
    PVOID FastIoDispatch;
    PVOID DriverInit;
    PVOID DriverStartIo;
    PDRIVER_UNLOAD DriverUnload;
    PDRIVER_DISPATCH MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1];
};

NTSTATUS NTAPI IoCreateDevice(PDRIVER_OBJECT DriverObject,
                              ULONG DeviceExtensionSize,
                              PVOID DeviceName OPTIONAL,
                              ULONG DeviceType,
                              ULONG DeviceCharacteristics,
                              BOOLEAN Exclusive,
                              PDEVICE_OBJECT *DeviceObject);
void NTAPI IoDeleteDevice(PDEVICE_OBJECT DeviceObject);
PDEVICE_OBJECT NTAPI IoAttachDeviceToDeviceStack(PDEVICE_OBJECT SourceDevice,
                                                 PDEVICE_OBJECT TargetDevice);
void NTAPI IoDetachDevice(PDEVICE_OBJECT TargetDevice);

PIRP NTAPI IoAllocateIrp(UCHAR StackSize, BOOLEAN ChargeQuota);
void NTAPI IoFreeIrp(PIRP Irp);
PIO_STACK_LOCATION NTAPI IoGetCurrentIrpStackLocation(PIRP Irp);
PIO_STACK_LOCATION NTAPI IoGetNextIrpStackLocation(PIRP Irp);
void NTAPI IoSetNextIrpStackLocation(PIRP Irp);
void NTAPI IoSetCompletionRoutine(PIRP Irp,
                                  PIO_COMPLETION_ROUTINE CompletionRoutine,
                                  PVOID Context,
                                  BOOLEAN InvokeOnSuccess,
                                  BOOLEAN InvokeOnError,
                                  BOOLEAN InvokeOnCancel);
NTSTATUS NTAPI IoCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp);
void NTAPI IoCompleteRequest(PIRP Irp, UCHAR PriorityBoost);
NTSTATUS NTAPI IofCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp);
void NTAPI IofCompleteRequest(PIRP Irp, UCHAR PriorityBoost);

#ifdef __cplusplus
}
#endif

#endif
