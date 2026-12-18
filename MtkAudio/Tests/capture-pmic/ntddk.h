/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host declarations for the capture PMIC client test only; not a Windows ABI. */
#ifndef CAPTURE_PMIC_TEST_NTDDK_H
#define CAPTURE_PMIC_TEST_NTDDK_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef void VOID,*PVOID;
typedef uint8_t UCHAR,BOOLEAN,*PBOOLEAN,KIRQL;
typedef uint16_t USHORT;
typedef uint32_t ULONG,*PULONG;
typedef uint64_t ULONGLONG,ULONG64,*PULONG64;
typedef int64_t LONGLONG;
typedef int32_t NTSTATUS,LONG;
typedef struct {unsigned Held;} KMUTEX;
typedef union {LONGLONG QuadPart;} LARGE_INTEGER,*PLARGE_INTEGER;
typedef struct {uint32_t Data1;uint16_t Data2,Data3;uint8_t Data4[8];} GUID,*LPGUID;
typedef enum {KernelMode,UserMode} KPROCESSOR_MODE;
#define TRUE 1
#define FALSE 0
#define Executive 0
#define PASSIVE_LEVEL 0
#define DISPATCH_LEVEL 2
#define MAXUSHORT 0xffffU
#define MAXULONGLONG UINT64_MAX
#define C_ASSERT(E) _Static_assert(E,#E)
#define _IRQL_requires_(Level)
#define NT_SUCCESS(S) ((NTSTATUS)(S)>=0)
#define RtlZeroMemory(P,N) memset((P),0,(N))
#define RtlEqualMemory(A,B,N) (!memcmp((A),(B),(N)))
#define RTL_NUMBER_OF(A) (sizeof(A)/sizeof((A)[0]))
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_TIMEOUT ((NTSTATUS)0x00000102)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xc000009c)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)0xc0000185)
#define STATUS_INTEGER_OVERFLOW ((NTSTATUS)0xc0000095)
#define STATUS_PRM_CONCURRENT_OPERATION ((NTSTATUS)0xc0ee0202)
#define STATUS_PRM_INTERFACE_INACCESSIBLE ((NTSTATUS)0xc0ee020d)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009a)
#define POOL_FLAG_NON_PAGED 0x40ULL
typedef struct _DEVICE_OBJECT *PDEVICE_OBJECT;
PVOID ExAllocatePool2(ULONGLONG Flags,size_t Bytes,ULONG Tag);
VOID ExFreePoolWithTag(PVOID P,ULONG Tag);
KIRQL KeGetCurrentIrql(VOID);
ULONGLONG KeQueryInterruptTimePrecise(PULONG64 Counter);
VOID KeStallExecutionProcessor(ULONG Microseconds);
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval);
VOID KeInitializeMutex(KMUTEX *,ULONG);
NTSTATUS KeWaitForSingleObject(PVOID,ULONG,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER);
LONG KeReleaseMutex(KMUTEX *,BOOLEAN);
#endif
