/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The part of the WDK that MtkNvData.c uses, for a host build with
 * -fshort-wchar. test-nvdata.py also compiles the driver sources with the
 * real headers, which checks the types. */
#ifndef NV_TEST_NTIFS_H
#define NV_TEST_NTIFS_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef void VOID, *PVOID, *HANDLE;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN;
typedef uint16_t USHORT;
typedef uint32_t ULONG, ACCESS_MASK;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef size_t SIZE_T;
typedef wchar_t WCHAR, *PWSTR, *PZZWSTR;
typedef const wchar_t *PCWSTR;
typedef const char *PCSTR;
typedef union { LONGLONG QuadPart; } LARGE_INTEGER, *PLARGE_INTEGER;
typedef struct DRIVER_OBJECT *PDRIVER_OBJECT;
typedef struct DEVICE_OBJECT *PDEVICE_OBJECT;
typedef struct { ULONG Data1; USHORT Data2, Data3; UCHAR Data4[8]; } GUID;
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } UNICODE_STRING;
typedef struct { HANDLE RootDirectory; UNICODE_STRING *ObjectName; ULONG Attributes; } OBJECT_ATTRIBUTES;
typedef struct { NTSTATUS Status; ULONG_PTR Information; } IO_STATUS_BLOCK;
typedef struct { int Type; LONG State; } KEVENT, *PKEVENT;

#define TRUE 1
#define FALSE 0
#define MAXULONG 0xffffffffU
#define PAGE_SIZE 4096U
#define C_ASSERT(E) _Static_assert(E, #E)
#define FIELD_OFFSET(T, F) ((LONG)offsetof(T, F))
#define RTL_NUMBER_OF(A) (sizeof(A) / sizeof((A)[0]))
#define UNREFERENCED_PARAMETER(P) (void)(P)
#define min(A, B) ((A) < (B) ? (A) : (B))
#define RtlSecureZeroMemory(D, N) memset((D), 0, (N))
#define RtlZeroMemory(P, N) memset(P, 0, N)
#define RtlCopyMemory memcpy
#define NT_SUCCESS(S) ((NTSTATUS)(S) >= 0)

#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_WAIT_0 ((NTSTATUS)0)
#define STATUS_WAIT_1 ((NTSTATUS)1)
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define STATUS_NO_MORE_FILES ((NTSTATUS)0x80000006)
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xc0000004)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_NO_SUCH_DEVICE ((NTSTATUS)0xc000000e)
#define STATUS_END_OF_FILE ((NTSTATUS)0xc0000011)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xc0000022)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xc0000023)
#define STATUS_OBJECT_NAME_INVALID ((NTSTATUS)0xc0000033)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034)
#define STATUS_OBJECT_NAME_COLLISION ((NTSTATUS)0xc0000035)
#define STATUS_CRC_ERROR ((NTSTATUS)0xc000003f)
#define STATUS_SHARING_VIOLATION ((NTSTATUS)0xc0000043)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009a)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xc000009c)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_DIRECTORY_NOT_EMPTY ((NTSTATUS)0xc0000101)
#define STATUS_FILE_CORRUPT_ERROR ((NTSTATUS)0xc0000102)
#define STATUS_NOT_A_DIRECTORY ((NTSTATUS)0xc0000103)
#define STATUS_NAME_TOO_LONG ((NTSTATUS)0xc0000106)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#define STATUS_CANNOT_DELETE ((NTSTATUS)0xc0000121)
#define STATUS_UNRECOGNIZED_VOLUME ((NTSTATUS)0xc000014f)
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)0xc0000185)
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)0xc0000206)
#define STATUS_NOT_FOUND ((NTSTATUS)0xc0000225)

#define FILE_READ_DATA 0x1U
#define FILE_LIST_DIRECTORY 0x1U
#define FILE_WRITE_DATA 0x2U
#define FILE_ADD_FILE 0x2U
#define FILE_TRAVERSE 0x20U
#define FILE_WRITE_ATTRIBUTES 0x100U
#define DELETE 0x10000U
#define SYNCHRONIZE 0x100000U
#define FILE_SHARE_READ 1U
#define FILE_SHARE_WRITE 2U
#define FILE_SHARE_DELETE 4U
#define FILE_OPEN 1U
#define FILE_CREATE 2U
#define FILE_OVERWRITE_IF 5U
#define FILE_DIRECTORY_FILE 0x1U
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20U
#define FILE_NON_DIRECTORY_FILE 0x40U
#define FILE_ATTRIBUTE_READONLY 0x1U
#define FILE_ATTRIBUTE_DIRECTORY 0x10U
#define FILE_ATTRIBUTE_NORMAL 0x80U
#define OBJ_CASE_INSENSITIVE 0x40U
#define OBJ_KERNEL_HANDLE 0x200U
#define OBJ_DONT_REPARSE 0x1000U
#define InitializeObjectAttributes(P, N, A, R, S) \
    (*(P) = (OBJECT_ATTRIBUTES){.RootDirectory = (R), .ObjectName = (N), .Attributes = (A)})
#define FLUSH_FLAGS_NO_SYNC 2U
#define FILE_DISPOSITION_DELETE 1U
#define FILE_DISPOSITION_POSIX_SEMANTICS 2U
#define FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE 0x10U

typedef enum {
    FileDirectoryInformation = 1, FileBasicInformation = 4, FileRenameInformation = 10,
    FileDispositionInformationEx = 64
} FILE_INFORMATION_CLASS;
typedef struct {
    ULONG NextEntryOffset, FileIndex;
    LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, EndOfFile, AllocationSize;
    ULONG FileAttributes, FileNameLength;
    WCHAR FileName[1];
} FILE_DIRECTORY_INFORMATION;
typedef struct {
    LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
    ULONG FileAttributes;
} FILE_BASIC_INFORMATION;
typedef struct {
    union { BOOLEAN ReplaceIfExists; ULONG Flags; };
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[1];
} FILE_RENAME_INFORMATION;
typedef struct { ULONG Flags; } FILE_DISPOSITION_INFORMATION_EX;

enum { NotificationEvent, SynchronizationEvent };
enum { WaitAll, WaitAny };
enum { Executive };
enum { KernelMode };
enum { EventCategoryDeviceInterfaceChange = 2 };
#define IO_NO_INCREMENT 0
#define PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES 1U
#define POOL_FLAG_PAGED 0x100ULL
typedef NTSTATUS DRIVER_NOTIFICATION_CALLBACK_ROUTINE(PVOID Notification, PVOID Context);

PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Bytes, ULONG Tag);
void ExFreePool(PVOID Block);
void KeInitializeEvent(PKEVENT Event, int Type, BOOLEAN State);
LONG KeSetEvent(PKEVENT Event, int Increment, BOOLEAN Wait);
LONG KeReadStateEvent(PKEVENT Event);
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
NTSTATUS KeWaitForMultipleObjects(ULONG Count, PVOID Events[], int Type, int Reason, int Mode, BOOLEAN Alertable,
                                  PLARGE_INTEGER Timeout, PVOID Blocks);
ULONGLONG KeQueryInterruptTime(void);
void RtlInitUnicodeString(UNICODE_STRING *String, PCWSTR Text);
NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PZZWSTR *Links);
NTSTATUS IoRegisterPlugPlayNotification(int Category, ULONG Flags, PVOID Data, PDRIVER_OBJECT Driver,
                                        DRIVER_NOTIFICATION_CALLBACK_ROUTINE *Callback, PVOID Context, PVOID *Entry);
NTSTATUS IoUnregisterPlugPlayNotificationEx(PVOID Entry);
NTSTATUS ZwOpenFile(HANDLE *File, ACCESS_MASK Access, OBJECT_ATTRIBUTES *Attributes, IO_STATUS_BLOCK *Io, ULONG Share,
                    ULONG Options);
NTSTATUS ZwCreateFile(HANDLE *File, ACCESS_MASK Access, OBJECT_ATTRIBUTES *Attributes, IO_STATUS_BLOCK *Io,
                      PLARGE_INTEGER Allocation, ULONG FileAttributes, ULONG Share, ULONG Disposition, ULONG Options,
                      PVOID Ea, ULONG EaBytes);
NTSTATUS ZwClose(HANDLE File);
NTSTATUS ZwDeviceIoControlFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, ULONG Code,
                               PVOID In, ULONG InBytes, PVOID Out, ULONG OutBytes);
NTSTATUS ZwReadFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, PVOID Data, ULONG Bytes,
                    PLARGE_INTEGER Offset, ULONG *Key);
NTSTATUS ZwWriteFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, PVOID Data, ULONG Bytes,
                     PLARGE_INTEGER Offset, ULONG *Key);
NTSTATUS ZwQueryDirectoryFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, PVOID Info,
                              ULONG Bytes, FILE_INFORMATION_CLASS Class, BOOLEAN Single, UNICODE_STRING *Name,
                              BOOLEAN Restart);
NTSTATUS ZwSetInformationFile(HANDLE File, IO_STATUS_BLOCK *Io, PVOID Info, ULONG Bytes, FILE_INFORMATION_CLASS Class);
NTSTATUS ZwFlushBuffersFile(HANDLE File, IO_STATUS_BLOCK *Io);
NTSTATUS ZwFlushBuffersFileEx(HANDLE File, ULONG Flags, PVOID Parameters, ULONG Bytes, IO_STATUS_BLOCK *Io);

/* The C library's own work on 32-bit characters here. */
static inline size_t NvLength(const WCHAR *Text)
{
    size_t Length = 0;
    while (Text[Length])
        ++Length;
    return Length;
}
static inline int NvCompare(const WCHAR *A, const WCHAR *B, size_t Most)
{
    for (; Most && *A && *A == *B; --Most)
        ++A, ++B;
    return Most ? (int)*A - (int)*B : 0;
}
#define wcslen NvLength
#define wcsncmp NvCompare
#define wcscmp(A, B) NvCompare(A, B, SIZE_MAX)
#endif
