/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HUB_TEST_WDF_H
#define HUB_TEST_WDF_H
#include <ntddk.h>

typedef void *WDFOBJECT, *WDFDRIVER, *WDFDEVICE, *WDFIOTARGET, *WDFWAITLOCK, *WDFINTERRUPT, *WDFDPC, *WDFTIMER,
             *WDFWORKITEM, *WDFREQUEST, *WDFCMRESLIST, *PWDFDEVICE_INIT, *WDFCONTEXT;
typedef enum { WdfPowerDeviceD0 = 1, WdfPowerDeviceD3 = 4, PowerDeviceD3 = 4, WdfPowerDeviceD3Final = 5 } WDF_POWER_DEVICE_STATE;
typedef NTSTATUS DRIVER_INITIALIZE(PDRIVER_OBJECT, PUNICODE_STRING);
typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_QUERY_REMOVE(WDFDEVICE);
typedef BOOLEAN EVT_WDF_INTERRUPT_ISR(WDFINTERRUPT, ULONG);
typedef VOID EVT_WDF_INTERRUPT_DPC(WDFINTERRUPT, WDFOBJECT);
typedef VOID EVT_WDF_DPC(WDFDPC);
typedef struct { EVT_WDF_DPC *EvtDpcFunc; BOOLEAN AutomaticSerialization; } WDF_DPC_CONFIG;
#define WDF_DPC_CONFIG_INIT(C, F) do { (C)->EvtDpcFunc = (F); (C)->AutomaticSerialization = TRUE; } while (0)
BOOLEAN WdfDpcEnqueue(WDFDPC);
BOOLEAN WdfDpcCancel(WDFDPC, BOOLEAN);
WDFOBJECT WdfDpcGetParentObject(WDFDPC);
typedef BOOLEAN EVT_WDF_INTERRUPT_SYNCHRONIZE(WDFINTERRUPT, WDFCONTEXT);
typedef VOID EVT_WDF_TIMER(WDFTIMER);
typedef VOID EVT_WDF_WORKITEM(WDFWORKITEM);
typedef NTSTATUS EVT_WDF_IO_TARGET_QUERY_REMOVE(WDFIOTARGET);

typedef struct { size_t ContextSize; WDFOBJECT ParentObject; } WDF_OBJECT_ATTRIBUTES;
typedef struct { EVT_WDF_DRIVER_DEVICE_ADD *EvtDriverDeviceAdd; ULONG DriverPoolTag; } WDF_DRIVER_CONFIG;
typedef struct {
    EVT_WDF_DEVICE_PREPARE_HARDWARE *EvtDevicePrepareHardware;
    EVT_WDF_DEVICE_RELEASE_HARDWARE *EvtDeviceReleaseHardware;
    EVT_WDF_DEVICE_D0_ENTRY *EvtDeviceD0Entry;
    EVT_WDF_DEVICE_D0_EXIT *EvtDeviceD0Exit;
    EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED *EvtDeviceD0EntryPostInterruptsEnabled;
    EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED *EvtDeviceD0ExitPreInterruptsDisabled;
    EVT_WDF_DEVICE_QUERY_REMOVE *EvtDeviceQueryRemove;
} WDF_PNPPOWER_EVENT_CALLBACKS;
typedef struct {
    EVT_WDF_INTERRUPT_ISR *EvtInterruptIsr;
    EVT_WDF_INTERRUPT_DPC *EvtInterruptDpc;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR InterruptRaw, InterruptTranslated;
} WDF_INTERRUPT_CONFIG;
typedef struct { PINTERFACE Interface; const GUID *InterfaceType; } WDF_QUERY_INTERFACE_CONFIG;
typedef struct { EVT_WDF_TIMER *EvtTimerFunc; } WDF_TIMER_CONFIG;
typedef struct { EVT_WDF_WORKITEM *EvtWorkItemFunc; } WDF_WORKITEM_CONFIG;
typedef struct {
    UNICODE_STRING TargetDeviceName;
    ULONG DesiredAccess, ShareAccess, CreateDisposition, FileAttributes;
    EVT_WDF_IO_TARGET_QUERY_REMOVE *EvtIoTargetQueryRemove;
} WDF_IO_TARGET_OPEN_PARAMS;
typedef struct { ULONG Flags; LONGLONG Timeout; } WDF_REQUEST_SEND_OPTIONS;
typedef struct { int Type; struct { PVOID Buffer; ULONG Length; } BufferType; } WDF_MEMORY_DESCRIPTOR;

#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WDF_NO_HANDLE NULL
#define WDF_REQUEST_SEND_OPTION_TIMEOUT 1u
#define WDF_REL_TIMEOUT_IN_MS(Ms) (-(LONGLONG)(Ms) * 10000)
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(Type, Name) \
    static inline Type *Name(WDFOBJECT Object) { return (Type *)TestWdfContext(Object); }
#define WDF_OBJECT_ATTRIBUTES_INIT(A) memset((A), 0, sizeof(*(A)))
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(A, Type) \
    do { WDF_OBJECT_ATTRIBUTES_INIT(A); (A)->ContextSize = sizeof(Type); } while (0)
#define WDF_DRIVER_CONFIG_INIT(C, Add) do { memset((C), 0, sizeof(*(C))); (C)->EvtDriverDeviceAdd = (Add); } while (0)
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(C) memset((C), 0, sizeof(*(C)))
#define WDF_INTERRUPT_CONFIG_INIT(C, Isr, Dpc) \
    do { memset((C), 0, sizeof(*(C))); (C)->EvtInterruptIsr = (Isr); (C)->EvtInterruptDpc = (Dpc); } while (0)
#define WDF_QUERY_INTERFACE_CONFIG_INIT(C, I, G, Cb) \
    do { (void)(Cb); (C)->Interface = (I); (C)->InterfaceType = (G); } while (0)
#define WDF_TIMER_CONFIG_INIT(C, F) do { memset((C), 0, sizeof(*(C))); (C)->EvtTimerFunc = (F); } while (0)
#define WDF_WORKITEM_CONFIG_INIT(C, F) do { memset((C), 0, sizeof(*(C))); (C)->EvtWorkItemFunc = (F); } while (0)
#define WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(P, Name, Access) \
    do { memset((P), 0, sizeof(*(P))); (P)->TargetDeviceName = *(Name); (P)->DesiredAccess = (Access); } while (0)
#define WDF_REQUEST_SEND_OPTIONS_INIT(O, F) do { memset((O), 0, sizeof(*(O))); (O)->Flags = (F); } while (0)
#define WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(O, T) ((O)->Timeout = (T))
#define WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(M, B, N) \
    do { (M)->Type = 1; (M)->BufferType.Buffer = (B); (M)->BufferType.Length = (ULONG)(N); } while (0)

PVOID TestWdfContext(WDFOBJECT Object);
NTSTATUS WdfDriverCreate(PDRIVER_OBJECT, PUNICODE_STRING, WDF_OBJECT_ATTRIBUTES *, WDF_DRIVER_CONFIG *, WDFDRIVER *);
VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT, WDF_PNPPOWER_EVENT_CALLBACKS *);
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *, WDF_OBJECT_ATTRIBUTES *, WDFDEVICE *);
NTSTATUS WdfDeviceAddQueryInterface(WDFDEVICE, WDF_QUERY_INTERFACE_CONFIG *);
NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE, const GUID *, PUNICODE_STRING);
PDEVICE_OBJECT WdfDeviceWdmGetPhysicalDevice(WDFDEVICE);
WDFIOTARGET WdfDeviceGetIoTarget(WDFDEVICE);
NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *, WDFWAITLOCK *);
NTSTATUS WdfWaitLockAcquire(WDFWAITLOCK, PLONGLONG);
VOID WdfWaitLockRelease(WDFWAITLOCK);
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFTIMER *);
NTSTATUS WdfDpcCreate(WDF_DPC_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFDPC *);
BOOLEAN WdfTimerStart(WDFTIMER, LONGLONG);
BOOLEAN WdfTimerStop(WDFTIMER, BOOLEAN);
WDFOBJECT WdfTimerGetParentObject(WDFTIMER);
NTSTATUS WdfWorkItemCreate(WDF_WORKITEM_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFWORKITEM *);
VOID WdfWorkItemEnqueue(WDFWORKITEM);
VOID WdfWorkItemFlush(WDFWORKITEM);
WDFOBJECT WdfWorkItemGetParentObject(WDFWORKITEM);
NTSTATUS WdfInterruptCreate(WDFDEVICE, WDF_INTERRUPT_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFINTERRUPT *);
WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT);
BOOLEAN WdfInterruptSynchronize(WDFINTERRUPT, EVT_WDF_INTERRUPT_SYNCHRONIZE *, WDFCONTEXT);
ULONG WdfCmResourceListGetCount(WDFCMRESLIST);
PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST, ULONG);
NTSTATUS WdfIoTargetCreate(WDFDEVICE, WDF_OBJECT_ATTRIBUTES *, WDFIOTARGET *);
NTSTATUS WdfIoTargetOpen(WDFIOTARGET, WDF_IO_TARGET_OPEN_PARAMS *);
VOID WdfIoTargetClose(WDFIOTARGET);
NTSTATUS WdfIoTargetQueryForInterface(WDFIOTARGET, const GUID *, PINTERFACE, USHORT, USHORT, PVOID);
NTSTATUS WdfIoTargetSendIoctlSynchronously(WDFIOTARGET, WDFREQUEST, ULONG, WDF_MEMORY_DESCRIPTOR *,
                                           WDF_MEMORY_DESCRIPTOR *, WDF_REQUEST_SEND_OPTIONS *, PULONG_PTR);
VOID WdfObjectDelete(WDFOBJECT);

typedef enum _WDF_POWER_POLICY_S0_IDLE_USER_CONTROL {
    IdleDoNotAllowUserControl = 0,
    IdleAllowUserControl = 1,
} WDF_POWER_POLICY_S0_IDLE_USER_CONTROL;
typedef enum _WDF_POWER_POLICY_S0_IDLE_TYPE {
    IdleCannotWakeFromS0 = 0,
    IdleCanWakeFromS0 = 1,
    IdleSystemManaged = 2,
} WDF_POWER_POLICY_S0_IDLE_TYPE;
typedef struct _WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS {
    ULONG Size;
    WDF_POWER_POLICY_S0_IDLE_TYPE IdleType;
    WDF_POWER_POLICY_S0_IDLE_USER_CONTROL UserControlOfIdleSettings;
    BOOLEAN Enabled;
    ULONG IdleTimeout;
    ULONG IdleTimeoutType;
    WDF_POWER_DEVICE_STATE DxState;
} WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS, *PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS;
#define WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(P, T)     do { memset((P), 0, sizeof(*(P))); (P)->Size = sizeof(*(P)); (P)->IdleType = (T);          (P)->DxState = PowerDeviceD3; } while (0)
NTSTATUS WdfDeviceAssignS0IdleSettings(WDFDEVICE, PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS);
NTSTATUS WdfDeviceStopIdle(WDFDEVICE, BOOLEAN);
VOID WdfDeviceResumeIdle(WDFDEVICE);
#endif
