/*
 * Host stand-in for the NDK / fmifs / debug.h surface that ntfslib's
 * formatter (ntfslib.c, files.c, bootsect.c) includes.
 *
 * The formatter sources are compiled UNMODIFIED from the tree under test with
 * -I on this directory, so <ndk/iofuncs.h>, <fmifs/fmifs.h>, <debug.h>, ...
 * resolve here instead of to ReactOS's real headers (which do not build with
 * a Linux host compiler).  Only what those three files use is declared.
 *
 * The Nt and Rtl entry points the formatter calls are renamed to FakeDisk*
 * so that the fake block device answering them (fakedisk.c) can never
 * collide with an NtClose/RtlAllocateHeap defined by a test or a driver unit
 * linked into the same binary.
 *
 * Built with -fshort-wchar: data.h initialises WCHAR arrays from L"" literals.
 */
#ifndef NTFSLIB_HOST_H
#define NTFSLIB_HOST_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#define NTOS_MODE_USER 1

/* ---- base types -------------------------------------------------------- */
typedef void      VOID, *PVOID;
typedef uint8_t   UCHAR, *PUCHAR, BYTE, *PBYTE, BOOLEAN, *PBOOLEAN;
typedef int8_t    CHAR, *PCHAR;
typedef uint16_t  USHORT, *PUSHORT, WCHAR, *PWCHAR, *PWSTR, *LPWSTR, WORD;
typedef const WCHAR *PCWSTR, *LPCWSTR;
typedef int16_t   SHORT;
typedef uint32_t  ULONG, *PULONG, DWORD, DWORD32, ACCESS_MASK;
typedef int32_t   LONG, *PLONG, NTSTATUS, BOOL;
typedef uint64_t  ULONGLONG, *PULONGLONG, DWORD64;
typedef int64_t   LONGLONG, *PLONGLONG;
typedef uintptr_t ULONG_PTR;
typedef size_t    SIZE_T;
typedef void     *HANDLE, **PHANDLE;

#define IN
#define OUT
#define OPTIONAL
#define NTAPI
#define TRUE  1
#define FALSE 0
#ifndef UNREFERENCED_PARAMETER
#define UNREFERENCED_PARAMETER(P) ((void)(P))
#endif
#define FIELD_OFFSET(t, f) ((LONG)offsetof(t, f))
#define ALIGN_DOWN_BY(size, align) ((ULONG_PTR)(size) & ~((ULONG_PTR)(align) - 1))
#define ALIGN_UP_BY(size, align)   ALIGN_DOWN_BY(((ULONG_PTR)(size) + (align) - 1), (align))

typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; };
    struct { ULONG LowPart; LONG HighPart; } u;
    LONGLONG QuadPart;
} LARGE_INTEGER, *PLARGE_INTEGER;

typedef union _ULARGE_INTEGER {
    struct { ULONG LowPart; ULONG HighPart; };
    struct { ULONG LowPart; ULONG HighPart; } u;
    ULONGLONG QuadPart;
} ULARGE_INTEGER, *PULARGE_INTEGER;

typedef struct _FILETIME {
    DWORD dwLowDateTime;
    DWORD dwHighDateTime;
} FILETIME, *PFILETIME, *LPFILETIME;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

/* ---- status ------------------------------------------------------------ */
#define STATUS_SUCCESS                ((NTSTATUS)0x00000000)
#define STATUS_UNSUCCESSFUL           ((NTSTATUS)0xC0000001)
#define STATUS_INVALID_PARAMETER      ((NTSTATUS)0xC000000D)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010)
#define STATUS_BUFFER_TOO_SMALL       ((NTSTATUS)0xC0000023)
#define STATUS_OBJECT_NAME_NOT_FOUND  ((NTSTATUS)0xC0000034)
#define STATUS_DISK_FULL              ((NTSTATUS)0xC000007F)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#define STATUS_DEVICE_DATA_ERROR      ((NTSTATUS)0xC000009C)
#define STATUS_INVALID_HANDLE         ((NTSTATUS)0xC0000008)
#define STATUS_ACCESS_DENIED          ((NTSTATUS)0xC0000022)
#define STATUS_NOT_LOCKED             ((NTSTATUS)0xC000002A)
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)

/* ---- I/O --------------------------------------------------------------- */
typedef struct _IO_STATUS_BLOCK {
    union { NTSTATUS Status; PVOID Pointer; };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef VOID (NTAPI *PIO_APC_ROUTINE)(PVOID, PIO_STATUS_BLOCK, ULONG);

typedef struct _OBJECT_ATTRIBUTES {
    ULONG           Length;
    HANDLE          RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG           Attributes;
    PVOID           SecurityDescriptor;
    PVOID           SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

#define InitializeObjectAttributes(p, n, a, r, s) do { \
        (p)->Length = sizeof(OBJECT_ATTRIBUTES);        \
        (p)->RootDirectory = (r);                       \
        (p)->ObjectName = (n);                          \
        (p)->Attributes = (a);                          \
        (p)->SecurityDescriptor = (s);                  \
        (p)->SecurityQualityOfService = NULL;           \
    } while (0)

#define SYNCHRONIZE                0x00100000
#define FILE_GENERIC_READ          0x00120089
#define FILE_GENERIC_WRITE         0x00120116
#define FILE_SHARE_READ            0x00000001
#define FILE_SHARE_WRITE           0x00000002
#define FILE_WRITE_THROUGH         0x00000002
#define FILE_SYNCHRONOUS_IO_ALERT  0x00000010

typedef enum _MEDIA_TYPE {
    Unknown = 0,
    RemovableMedia = 11,
    FixedMedia = 12
} MEDIA_TYPE, *PMEDIA_TYPE;

typedef struct _DISK_GEOMETRY {
    LARGE_INTEGER Cylinders;
    MEDIA_TYPE    MediaType;
    ULONG         TracksPerCylinder;
    ULONG         SectorsPerTrack;
    ULONG         BytesPerSector;
} DISK_GEOMETRY, *PDISK_GEOMETRY;

typedef struct _GET_LENGTH_INFORMATION {
    LARGE_INTEGER Length;
} GET_LENGTH_INFORMATION, *PGET_LENGTH_INFORMATION;

typedef enum _PARTITION_STYLE {
    PARTITION_STYLE_MBR = 0,
    PARTITION_STYLE_GPT = 1,
    PARTITION_STYLE_RAW = 2
} PARTITION_STYLE;

typedef struct _PARTITION_INFORMATION_EX {
    PARTITION_STYLE PartitionStyle;
    LARGE_INTEGER   StartingOffset;
    LARGE_INTEGER   PartitionLength;
    ULONG           PartitionNumber;
    BOOLEAN         RewritePartition;
    BYTE            Opaque[112];   /* MBR/GPT union: never read by ntfslib */
} PARTITION_INFORMATION_EX, *PPARTITION_INFORMATION_EX;

#define IOCTL_DISK_GET_DRIVE_GEOMETRY     0x00070000
#define IOCTL_DISK_GET_PARTITION_INFO_EX  0x00070048
#define IOCTL_DISK_GET_LENGTH_INFO        0x0007405C
#define FSCTL_LOCK_VOLUME                 0x00090018
#define FSCTL_UNLOCK_VOLUME               0x0009001C
#define FSCTL_DISMOUNT_VOLUME             0x00090020

#define NtOpenFile             FakeDiskNtOpenFile
#define NtDeviceIoControlFile  FakeDiskNtDeviceIoControlFile
#define NtFsControlFile        FakeDiskNtFsControlFile
#define NtWriteFile            FakeDiskNtWriteFile
#define NtFlushBuffersFile     FakeDiskNtFlushBuffersFile
#define NtClose                FakeDiskNtClose
#define NtGetTickCount         FakeDiskNtGetTickCount
#define RtlAllocateHeap        FakeDiskRtlAllocateHeap
#define RtlFreeHeap            FakeDiskRtlFreeHeap
#define RtlGetProcessHeap      FakeDiskRtlGetProcessHeap
#define RtlRandom              FakeDiskRtlRandom

NTSTATUS NtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
                    POBJECT_ATTRIBUTES ObjectAttributes, PIO_STATUS_BLOCK Iosb,
                    ULONG ShareAccess, ULONG OpenOptions);
NTSTATUS NtDeviceIoControlFile(HANDLE FileHandle, HANDLE Event,
                               PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
                               PIO_STATUS_BLOCK Iosb, ULONG IoControlCode,
                               PVOID InputBuffer, ULONG InputLength,
                               PVOID OutputBuffer, ULONG OutputLength);
NTSTATUS NtFsControlFile(HANDLE FileHandle, HANDLE Event,
                         PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
                         PIO_STATUS_BLOCK Iosb, ULONG FsControlCode,
                         PVOID InputBuffer, ULONG InputLength,
                         PVOID OutputBuffer, ULONG OutputLength);
NTSTATUS NtWriteFile(HANDLE FileHandle, HANDLE Event,
                     PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
                     PIO_STATUS_BLOCK Iosb, PVOID Buffer, ULONG Length,
                     PLARGE_INTEGER ByteOffset, PULONG Key);
NTSTATUS NtFlushBuffersFile(HANDLE FileHandle, PIO_STATUS_BLOCK Iosb);
NTSTATUS NtClose(HANDLE Handle);

/* ---- Rtl --------------------------------------------------------------- */
#define HEAP_ZERO_MEMORY 0x00000008
PVOID  RtlAllocateHeap(HANDLE Heap, ULONG Flags, SIZE_T Size);
BOOLEAN RtlFreeHeap(HANDLE Heap, ULONG Flags, PVOID Ptr);
HANDLE RtlGetProcessHeap(VOID);
ULONG  RtlRandom(PULONG Seed);

#define RtlZeroMemory(d, n)    memset((d), 0, (n))
#define RtlFillMemory(d, n, v) memset((d), (v), (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define RtlMoveMemory(d, s, n) memmove((d), (s), (n))
#define RtlEqualMemory(a, b, n) (memcmp((a), (b), (n)) == 0)

/* ---- KUSER_SHARED_DATA: only the system time is read ------------------- */
typedef struct _KSYSTEM_TIME {
    ULONG LowPart;
    LONG  High1Time;
    LONG  High2Time;
} KSYSTEM_TIME;

typedef struct _FAKEDISK_SHARED_DATA {
    KSYSTEM_TIME SystemTime;
} FAKEDISK_SHARED_DATA;

extern volatile FAKEDISK_SHARED_DATA FakeDiskSharedUserData;
#define SharedUserData (&FakeDiskSharedUserData)

/* ---- fmifs ------------------------------------------------------------- */
typedef enum {
    PROGRESS,
    DONEWITHSTRUCTURE,
    UNKNOWN2, UNKNOWN3, UNKNOWN4, UNKNOWN5,
    INSUFFICIENTRIGHTS,
    FSNOTSUPPORTED,
    VOLUMEINUSE,
    UNKNOWN9, UNKNOWNA,
    DONE,
    UNKNOWNC, UNKNOWND,
    OUTPUT,
    STRUCTUREPROGRESS,
    CLUSTERSIZETOOSMALL
} CALLBACKCOMMAND;

typedef BOOLEAN (NTAPI *PFMIFSCALLBACK)(CALLBACKCOMMAND Command, ULONG SubAction,
                                        PVOID ActionInfo);

/* ---- debug.h ----------------------------------------------------------- */
/* ntfslib's DPRINT1 formats (%wZ, %I64u) are not host printf formats. */
#define DPRINT1(...) do { } while (0)
#define DPRINT(...)  do { } while (0)
/* Live, as in a checked build: a formatter assertion is a formatter bug. */
#include <stdio.h>
#define ASSERT(x) do { if (!(x)) { \
        fprintf(stderr, "ntfslib ASSERT FAILED: %s (%s:%d)\n", #x, __FILE__, __LINE__); \
        abort(); } } while (0)

#endif /* NTFSLIB_HOST_H */
