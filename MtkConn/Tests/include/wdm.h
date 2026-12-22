// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef CONN_TEST_WDM_H
#define CONN_TEST_WDM_H

#include "../../../MtkBtif/Tests/include/ntddk.h"

typedef UCHAR *PUCHAR;
typedef ULONG *PULONG;
typedef ULONGLONG *PULONGLONG;
typedef PHYSICAL_ADDRESS LARGE_INTEGER;
typedef struct { ULONG A; USHORT B, C; UCHAR D[8]; } GUID;
typedef struct {
    USHORT Size, Version;
    PVOID Context;
    void (*InterfaceReference)(PVOID);
    void (*InterfaceDereference)(PVOID);
} INTERFACE;
typedef enum { MmNonCached } MEMORY_CACHING_TYPE;

typedef void (*PINTERFACE_REFERENCE)(PVOID);
typedef void (*PINTERFACE_DEREFERENCE)(PVOID);
typedef UCHAR KIRQL;
typedef uintptr_t KSPIN_LOCK;
typedef struct { unsigned Id; } KINTERRUPT, *PKINTERRUPT;
typedef struct _KDPC *PKDPC;
typedef VOID KDEFERRED_ROUTINE(PKDPC, PVOID, PVOID, PVOID);
typedef BOOLEAN KSERVICE_ROUTINE(PKINTERRUPT, PVOID);
typedef struct _KDPC {
    KDEFERRED_ROUTINE *Callback;
    PVOID Context;
    BOOLEAN Queued;
} KDPC;
typedef enum { LevelSensitive, Latched } KINTERRUPT_MODE;
typedef struct {
    ULONG Version;
    struct {
        PVOID PhysicalDeviceObject;
        PKINTERRUPT *InterruptObject;
        KSERVICE_ROUTINE *ServiceRoutine;
        PVOID ServiceContext;
        ULONG Vector;
        KIRQL Irql, SynchronizeIrql;
        uint64_t ProcessorEnableMask;
        KINTERRUPT_MODE InterruptMode;
    } FullySpecified;
} IO_CONNECT_INTERRUPT_PARAMETERS;
typedef struct {
    ULONG Version;
    struct { PKINTERRUPT InterruptObject; } ConnectionContext;
} IO_DISCONNECT_INTERRUPT_PARAMETERS;

#define CONNECT_FULLY_SPECIFIED 1U
#define DISPATCH_LEVEL 2U
typedef struct { LONG Signaled; } KEVENT;
#define NotificationEvent 0
#define SynchronizationEvent 1
#define Executive 0
VOID KeInitializeEvent(KEVENT *, int, BOOLEAN);
LONG KeSetEvent(KEVENT *, LONG, BOOLEAN);
VOID KeClearEvent(KEVENT *);
LONG KeReadStateEvent(KEVENT *);
NTSTATUS KeWaitForSingleObject(PVOID, int, int, BOOLEAN, LARGE_INTEGER *);
VOID KeInitializeDpc(PKDPC, KDEFERRED_ROUTINE *, PVOID);
BOOLEAN KeInsertQueueDpc(PKDPC, PVOID, PVOID);
VOID KeFlushQueuedDpcs(VOID);
VOID KeInitializeSpinLock(KSPIN_LOCK *);
VOID KeAcquireSpinLock(KSPIN_LOCK *, KIRQL *);
VOID KeReleaseSpinLock(KSPIN_LOCK *, KIRQL);
LONG InterlockedOr(volatile LONG *, LONG);
LONG InterlockedExchange(volatile LONG *, LONG);
LONG InterlockedCompareExchange(volatile LONG *, LONG, LONG);
NTSTATUS IoConnectInterruptEx(IO_CONNECT_INTERRUPT_PARAMETERS *);
VOID IoDisconnectInterruptEx(IO_DISCONNECT_INTERRUPT_PARAMETERS *);

#ifndef C_ASSERT
#define C_ASSERT(Test) _Static_assert((Test), #Test)
#endif

#define _IRQL_requires_(Level)
#define NTAPI
#define PASSIVE_LEVEL 0
#define KernelMode 0
#define MAXLONGLONG INT64_MAX
#define MAXULONG UINT32_MAX
#define RTL_NUMBER_OF(Elements) (sizeof(Elements) / sizeof((Elements)[0]))
#ifndef PAGE_READONLY
#define PAGE_READONLY 2
#endif
#ifndef PAGE_WRITECOMBINE
#define PAGE_WRITECOMBINE 0x400
#endif
#define CM_RESOURCE_MEMORY_READ_ONLY 1
#define CM_RESOURCE_MEMORY_WRITE_ONLY 2
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xc00002b6)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)0xc0000185)
#define STATUS_PRM_CONCURRENT_OPERATION ((NTSTATUS)0xc0ee0202)
#define STATUS_PRM_INTERFACE_INACCESSIBLE ((NTSTATUS)0xc0ee020d)

PVOID MmAllocateContiguousMemorySpecifyCache(SIZE_T, PHYSICAL_ADDRESS, PHYSICAL_ADDRESS,
                                            PHYSICAL_ADDRESS, MEMORY_CACHING_TYPE);
VOID MmFreeContiguousMemory(PVOID);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID);
UCHAR KeGetCurrentIrql(VOID);
VOID KeStallExecutionProcessor(ULONG);
NTSTATUS KeDelayExecutionThread(int, BOOLEAN, const LARGE_INTEGER *);
VOID KeMemoryBarrier(VOID);
ULONG READ_REGISTER_ULONG(volatile ULONG *);
USHORT READ_REGISTER_USHORT(volatile USHORT *);
VOID WRITE_REGISTER_USHORT(volatile USHORT *, USHORT);
VOID WRITE_REGISTER_ULONG(volatile ULONG *, ULONG);
VOID WRITE_REGISTER_BUFFER_ULONG(volatile ULONG *, PULONG, ULONG);
VOID RtlCopyMemory(PVOID, const void *, SIZE_T);
PVOID RtlSecureZeroMemory(PVOID, SIZE_T);

#endif
