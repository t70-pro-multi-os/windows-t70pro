/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host-only additions for the C kernel services (AudioAmplifiers/PlatformMap/
 * Diagnostic). Reduced shapes, not Windows ABI declarations. */
#ifndef MTK_TEST_AUDIO_HARDWARE_NTDDK
#define MTK_TEST_AUDIO_HARDWARE_NTDDK
#include "../include/ntddk.h"
#include "../include/wdf.h"
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034)
#define STATUS_INVALID_IMAGE_FORMAT ((NTSTATUS)0xc000007b)
#define STATUS_END_OF_FILE ((NTSTATUS)0xc0000011)
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)0xc0000185)
#define POOL_FLAG_PAGED 0x100ULL
#define PAGE_READONLY 0x02u
typedef size_t SIZE_T;typedef const WCHAR *PCWSTR;typedef void *HANDLE;
typedef union {int64_t QuadPart;} LARGE_INTEGER;
typedef enum {KernelMode} KPROCESSOR_MODE;
struct _DEVICE_OBJECT {void *DeviceExtension;PDRIVER_OBJECT DriverObject;};
typedef struct {NTSTATUS Status;ULONG_PTR Information;} IO_STATUS_BLOCK;
typedef struct {ULONG Length;HANDLE RootDirectory;UNICODE_STRING *ObjectName;ULONG Attributes;} OBJECT_ATTRIBUTES;
#define OBJ_CASE_INSENSITIVE 0x40u
#define OBJ_KERNEL_HANDLE 0x200u
#define OBJ_DONT_REPARSE 0x1000u
#define InitializeObjectAttributes(P,N,A,R,S) do{(P)->Length=sizeof(*(P));(P)->RootDirectory=(R);(P)->ObjectName=(N);(P)->Attributes=(A);(void)(S);}while(0)
#define FILE_READ_DATA 1u
#define FILE_READ_ATTRIBUTES 0x80u
#define SYNCHRONIZE 0x100000u
#define FILE_SHARE_READ 1u
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20u
#define FILE_NON_DIRECTORY_FILE 0x40u
typedef struct {LARGE_INTEGER AllocationSize,EndOfFile;ULONG NumberOfLinks;BOOLEAN DeletePending,Directory;} FILE_STANDARD_INFORMATION;
typedef enum {FileStandardInformation=5} FILE_INFORMATION_CLASS;
typedef enum {DriverDirectoryImage} DRIVER_DIRECTORY_TYPE;
NTSTATUS IoGetDriverDirectory(PDRIVER_OBJECT,DRIVER_DIRECTORY_TYPE,ULONG,HANDLE *);
NTSTATUS ZwOpenFile(HANDLE *,ULONG,OBJECT_ATTRIBUTES *,IO_STATUS_BLOCK *,ULONG,ULONG);
NTSTATUS ZwQueryInformationFile(HANDLE,IO_STATUS_BLOCK *,void *,ULONG,FILE_INFORMATION_CLASS);
NTSTATUS ZwReadFile(HANDLE,HANDLE,void *,void *,IO_STATUS_BLOCK *,void *,ULONG,LARGE_INTEGER *,ULONG *);
NTSTATUS ZwClose(HANDLE);
void RtlInitUnicodeString(UNICODE_STRING *,PCWSTR);
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE,BOOLEAN,LARGE_INTEGER *);
void KeQuerySystemTimePrecise(LARGE_INTEGER *);
#define RtlZeroMemory(P,N) memset((P),0,(N))
#include <string.h>
#define DPFLTR_IHVAUDIO_ID 81
#define DPFLTR_ERROR_LEVEL 0
#define DPFLTR_INFO_LEVEL 3
ULONG DbgPrintEx(ULONG,ULONG,const char *,...);
#define PLUGPLAY_REGKEY_DEVICE 1
#define KEY_SET_VALUE 2u
#define REG_DWORD 4u
#define REG_BINARY 3u
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT,ULONG,ULONG,HANDLE *);
NTSTATUS ZwSetValueKey(HANDLE,UNICODE_STRING *,ULONG,ULONG,void *,ULONG);
#define KEY_QUERY_VALUE 1u
#define MAXULONG 0xffffffffu
typedef enum {KeyValuePartialInformation=2} KEY_VALUE_INFORMATION_CLASS;
typedef struct {ULONG TitleIndex;ULONG Type;ULONG DataLength;UCHAR Data[1];} KEY_VALUE_PARTIAL_INFORMATION;
NTSTATUS ZwQueryValueKey(HANDLE,UNICODE_STRING *,KEY_VALUE_INFORMATION_CLASS,void *,ULONG,ULONG *);
NTSTATUS ZwDeleteValueKey(HANDLE,UNICODE_STRING *);
NTSTATUS ZwFlushKey(HANDLE);
/* The notes thread (AudioAttempt.c). */
typedef uintptr_t KSPIN_LOCK;typedef unsigned char KIRQL;
typedef struct {int Signaled;} KEVENT;
typedef enum {NotificationEvent,SynchronizationEvent} EVENT_TYPE;
typedef enum {Executive} KWAIT_REASON;
#define IO_NO_INCREMENT 0
#define THREAD_ALL_ACCESS 0x1fffffu
#define RtlCopyMemory(D,S,N) memcpy((D),(S),(N))
void KeInitializeSpinLock(KSPIN_LOCK *);
void KeAcquireSpinLock(KSPIN_LOCK *,KIRQL *);
void KeReleaseSpinLock(KSPIN_LOCK *,KIRQL);
void KeInitializeEvent(KEVENT *,EVENT_TYPE,BOOLEAN);
LONG KeSetEvent(KEVENT *,LONG,BOOLEAN);
NTSTATUS KeWaitForSingleObject(void *,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,LARGE_INTEGER *);
NTSTATUS IoCreateSystemThread(void *,HANDLE *,ULONG,OBJECT_ATTRIBUTES *,HANDLE,void *,void (*)(void *),void *);
#endif
