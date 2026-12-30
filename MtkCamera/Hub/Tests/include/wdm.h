/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host stand-ins for the kernel declarations Hub/Driver.c uses. The test
 * (Hub/Tests/HubDriverTest.c) implements every function declared here. */
#ifndef HUB_TEST_WDM_H
#define HUB_TEST_WDM_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <wchar.h>

#define VOID void
typedef void *PVOID, *HANDLE, *PDEVICE_OBJECT, *PDRIVER_OBJECT;
typedef int32_t NTSTATUS, LONG;
typedef uint32_t ULONG, *PULONG;
typedef int64_t LONGLONG, LONG64, *PLONGLONG;
typedef uint64_t ULONGLONG, *PULONGLONG;
typedef char CHAR;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN, KIRQL;
typedef int16_t SHORT;
typedef uint16_t USHORT;
typedef size_t SIZE_T;
typedef uintptr_t ULONG_PTR, KSPIN_LOCK, *PULONG_PTR;
typedef wchar_t WCHAR, *PWSTR;
typedef const WCHAR *PCWSTR;
typedef union { struct { ULONG LowPart; LONG HighPart; } u; LONGLONG QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { PHYSICAL_ADDRESS BaseAddress; LARGE_INTEGER NumberOfBytes; } PHYSICAL_MEMORY_RANGE, *PPHYSICAL_MEMORY_RANGE;
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct { ULONG Data1; USHORT Data2, Data3; UCHAR Data4[8]; } GUID;
typedef struct {
    USHORT Size, Version;
    PVOID Context;
    void (*InterfaceReference)(PVOID);
    void (*InterfaceDereference)(PVOID);
} INTERFACE, *PINTERFACE;
typedef struct { int Type, Signaled; } KEVENT;
typedef enum { MmNonCached, MmCached } MEMORY_CACHING_TYPE;
typedef enum { NotificationEvent, SynchronizationEvent } EVENT_TYPE;
enum { Executive = 0, KernelMode = 0 };

typedef struct {
    UCHAR Type, ShareDisposition;
    USHORT Flags;
    union {
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory;
        struct { ULONG Level, Vector; ULONG_PTR Affinity; } Interrupt;
        struct { UCHAR Class, Type, Reserved1, Reserved2; ULONG IdLowPart, IdHighPart; } Connection;
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
#define CmResourceTypeInterrupt 2
#define CmResourceTypeMemory 3
#define CmResourceTypeDevicePrivate 0x81
#define CmResourceTypeConnection 0x84
#define CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE 0
#define CM_RESOURCE_INTERRUPT_MESSAGE 2
#define CM_RESOURCE_CONNECTION_CLASS_GPIO 1
#define CM_RESOURCE_CONNECTION_CLASS_SERIAL 2
#define CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG 3
#define CM_RESOURCE_CONNECTION_TYPE_GPIO_IO 2
#define CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C 1
#define CM_RESOURCE_CONNECTION_TYPE_FUNCTION_CONFIG 1

#define TRUE 1
#define FALSE 0
#define NTAPI
#define UNICODE_NULL ((WCHAR)0)
#define UNREFERENCED_PARAMETER(P) ((void)(P))
#define ARRAYSIZE(A) (sizeof(A) / sizeof((A)[0]))
#define NT_SUCCESS(S) ((NTSTATUS)(S) >= 0)
#define PASSIVE_LEVEL 0
#define DISPATCH_LEVEL 2
#define PAGE_SIZE 4096u
#define PAGE_READWRITE 0x04u
#define PAGE_NOCACHE 0x200u
#define IO_NO_INCREMENT 0
#define REG_BINARY 3u
#define KEY_SET_VALUE 0x0002u
#define PLUGPLAY_REGKEY_DEVICE 1u
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_READ_ATTRIBUTES 0x80u
#define FILE_SHARE_READ 1u
#define FILE_SHARE_WRITE 2u
#define FILE_OPEN 1u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define RtlCopyMemory memcpy
#define RtlZeroMemory(P, N) memset((P), 0, (N))

#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_NO_MORE_ENTRIES ((NTSTATUS)0x8000001A)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000D)
#define STATUS_NO_SUCH_DEVICE ((NTSTATUS)0xC000000E)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xC000009D)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BB)
#define STATUS_INTERNAL_ERROR ((NTSTATUS)0xC00000E5)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xC0000182)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184)
#define STATUS_DEVICE_PROTOCOL_ERROR ((NTSTATUS)0xC0000186)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xC0000483)

/* Every interlocked operation is a point where an interrupt on this
 * processor, or a routine on another one, may come in: the test runs its
 * hook after each (see the interleaving tests in HubDriverTest.c). */
VOID TestInterlockedStep(VOID);
#define TEST_INTERLOCKED(T, Op) T R_ = (Op); TestInterlockedStep(); return R_
static inline LONG InterlockedIncrement(volatile LONG *P) { TEST_INTERLOCKED(LONG, __atomic_add_fetch(P, 1, __ATOMIC_SEQ_CST)); }
static inline LONG InterlockedDecrement(volatile LONG *P) { TEST_INTERLOCKED(LONG, __atomic_sub_fetch(P, 1, __ATOMIC_SEQ_CST)); }
static inline LONG InterlockedExchange(volatile LONG *P, LONG V) { TEST_INTERLOCKED(LONG, __atomic_exchange_n(P, V, __ATOMIC_SEQ_CST)); }
static inline LONG InterlockedOr(volatile LONG *P, LONG V) { TEST_INTERLOCKED(LONG, __atomic_fetch_or(P, V, __ATOMIC_SEQ_CST)); }
static inline LONG InterlockedCompareExchange(volatile LONG *P, LONG V, LONG C)
{
    __atomic_compare_exchange_n(P, &C, V, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    TestInterlockedStep();
    return C;
}
static inline LONG64 InterlockedExchange64(volatile LONG64 *P, LONG64 V) { TEST_INTERLOCKED(LONG64, __atomic_exchange_n(P, V, __ATOMIC_SEQ_CST)); }
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *P, LONG64 V) { TEST_INTERLOCKED(LONG64, __atomic_fetch_add(P, V, __ATOMIC_SEQ_CST)); }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *P, LONG64 V, LONG64 C)
{
    __atomic_compare_exchange_n(P, &C, V, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    TestInterlockedStep();
    return C;
}
static inline VOID RtlInitUnicodeString(UNICODE_STRING *S, PCWSTR Text)
{
    USHORT Bytes = (USHORT)(wcslen(Text) * sizeof(WCHAR));
    S->Length = Bytes; S->MaximumLength = (USHORT)(Bytes + sizeof(WCHAR)); S->Buffer = (PWSTR)Text;
}

KIRQL KeGetCurrentIrql(VOID);
VOID TestAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *Old);
#define KeAcquireSpinLock(L, O) TestAcquireSpinLock((L), (O))
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL New);
VOID KeInitializeSpinLock(KSPIN_LOCK *Lock);
VOID KeInitializeEvent(KEVENT *Event, EVENT_TYPE Type, BOOLEAN State);
LONG KeSetEvent(KEVENT *Event, LONG Increment, BOOLEAN Wait);
VOID KeClearEvent(KEVENT *Event);
NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, LARGE_INTEGER *Timeout);
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, LARGE_INTEGER *Interval);
VOID KeStallExecutionProcessor(ULONG Microseconds);
ULONGLONG KeQueryInterruptTime(VOID);
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *Frequency);
ULONG READ_REGISTER_ULONG(volatile ULONG *Register);
VOID WRITE_REGISTER_ULONG(volatile ULONG *Register, ULONG Value);
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Physical, SIZE_T Bytes, ULONG Protect);
VOID MmUnmapIoSpace(PVOID Address, SIZE_T Bytes);
PVOID MmAllocateContiguousMemorySpecifyCache(SIZE_T Bytes, PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High,
                                             PHYSICAL_ADDRESS Boundary, MEMORY_CACHING_TYPE Cache);
VOID MmFreeContiguousMemorySpecifyCache(PVOID Address, SIZE_T Bytes, MEMORY_CACHING_TYPE Cache);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID Address);
PPHYSICAL_MEMORY_RANGE MmGetPhysicalMemoryRanges(VOID);
NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PWSTR *List);
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT Pdo, ULONG Type, ULONG Access, HANDLE *Key);
NTSTATUS ZwSetValueKey(HANDLE Key, UNICODE_STRING *Name, ULONG Index, ULONG Type, PVOID Data, ULONG Bytes);
NTSTATUS ZwFlushKey(HANDLE Key);
NTSTATUS ZwClose(HANDLE Handle);
VOID ExFreePool(PVOID Pool);

#endif
