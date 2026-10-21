/*
 * freeldr_host: <freeldr.h> for compiling freeldr's file-system readers
 * (boot/freeldr/freeldr/lib/fs/*.c) unmodified on the host.  It supplies the
 * ARC types and the few loader services those readers call; the device is a
 * host file (FreeldrHostAttach), read through ArcSeek/ArcRead.  Build with
 * -fshort-wchar so L"" literals are the loader's 16-bit WCHARs.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>

typedef uint8_t UCHAR, *PUCHAR, BOOLEAN, *PBOOLEAN;
typedef char CHAR, *PCHAR;
typedef const char *PCSTR;
typedef uint16_t USHORT, *PUSHORT, WCHAR, *PWCHAR;
typedef const WCHAR *PCWSTR;
typedef uint32_t ULONG, *PULONG;
typedef int32_t LONG;
typedef uint64_t ULONGLONG, *PULONGLONG;
typedef int64_t LONGLONG;
typedef void VOID, *PVOID;
typedef uint64_t ULONG64;
typedef int64_t LONG64;
typedef const char *PCCH;
typedef size_t SIZE_T;
#define _In_
#define _Out_
#define _Inout_
#define _In_opt_
#define _Out_opt_
#include <assert.h>
#define ASSERT(x) assert(x)
#define FIELD_OFFSET(type, field) ((LONG)offsetof(type, field))
typedef union { struct { ULONG LowPart; LONG HighPart; } u; LONGLONG QuadPart; } LARGE_INTEGER;
#define TRUE 1
#define FALSE 0
#define ANSI_NULL ((CHAR)0)
#ifndef min
#define min(a, b) (((a) < (b)) ? (a) : (b))
#endif
#define RTL_FIELD_SIZE(type, field) (sizeof(((type *)0)->field))
#define RtlCopyMemory memcpy
#define RtlZeroMemory(d, l) memset((d), 0, (l))
#define RtlEqualMemory(a, b, l) (memcmp((a), (b), (l)) == 0)
#define _M_IX86 1

typedef enum { ESUCCESS, E2BIG, EACCES, EAGAIN, EBADF, EBUSY, EFAULT, EINVAL, EIO, EISDIR,
               EMFILE, EMLINK, ENAMETOOLONG, ENODEV, ENOENT, ENOEXEC, ENOMEM, ENOSPC,
               ENOTDIR, ENOTTY, ENXIO, EROFS, EMAXIMUM } ARC_STATUS_CODES;
#undef EACCES
#undef EINVAL
#undef EIO
#undef EISDIR
#undef ENOENT
#undef ENOMEM
typedef ULONG ARC_STATUS;
typedef enum { SeekAbsolute, SeekRelative } SEEKMODE;
typedef enum { OpenReadOnly, OpenWriteOnly, OpenReadWrite } OPENMODE;
typedef enum { ReadOnlyFile = 1, HiddenFile = 2, SystemFile = 4, ArchiveFile = 8,
               DirectoryFile = 0x10, DeleteFile = 0x20 } FILEATTRIBUTES;
typedef struct
{
    LARGE_INTEGER StartingAddress;
    LARGE_INTEGER EndingAddress;
    LARGE_INTEGER CurrentAddress;
    ULONG Type;
    ULONG FileNameLength;
    UCHAR Attributes;
    CHAR FileName[32];
} FILEINFORMATION;
typedef ARC_STATUS (*ARC_CLOSE)(ULONG);
typedef ARC_STATUS (*ARC_GET_FILE_INFORMATION)(ULONG, FILEINFORMATION *);
typedef ARC_STATUS (*ARC_OPEN)(CHAR *, OPENMODE, ULONG *);
typedef ARC_STATUS (*ARC_READ)(ULONG, VOID *, ULONG, ULONG *);
typedef ARC_STATUS (*ARC_SEEK)(ULONG, LARGE_INTEGER *, SEEKMODE);
typedef struct tagDEVVTBL
{
    ARC_CLOSE Close;
    ARC_GET_FILE_INFORMATION GetFileInformation;
    ARC_OPEN Open;
    ARC_READ Read;
    ARC_SEEK Seek;
    PCWSTR ServiceName;
} DEVVTBL;
#define MAX_FDS 60

ARC_STATUS ArcSeek(ULONG FileId, LARGE_INTEGER *Position, SEEKMODE SeekMode);
ARC_STATUS ArcRead(ULONG FileId, VOID *Buffer, ULONG N, ULONG *Count);
PVOID FrLdrTempAlloc(size_t Size, ULONG Tag);
VOID FrLdrTempFree(PVOID Allocation, ULONG Tag);
VOID FileSystemError(PCSTR ErrorString);
VOID FsSetDeviceSpecific(ULONG FileId, PVOID Specific);
PVOID FsGetDeviceSpecific(ULONG FileId);
ULONG FsGetDeviceId(ULONG FileId);
ULONG FsGetNumPathParts(PCSTR Path);
VOID FsGetFirstNameFromPath(PCHAR Buffer, PCSTR Path);

#include <fs/ntfs.h>   /* -I boot/freeldr/freeldr/include */
