// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef BTIF_TEST_WDF_H
#define BTIF_TEST_WDF_H
#include "../../../MtkConn/Tests/include/wdm.h"
#include "../../../MtkConn/Tests/include/wdf.h"

#define WDF_NO_HANDLE NULL
#define STATUS_DEVICE_RESET_REQUIRED ((NTSTATUS)0x800001b6)
#define STATUS_DATA_ERROR ((NTSTATUS)0xc000003e)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xc0000010)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xc0000023)
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define STATUS_OBJECT_NAME_EXISTS ((NTSTATUS)0x40000000)
#define STATUS_NO_SUCH_DEVICE ((NTSTATUS)0xc000000e)
#ifndef C_ASSERT
#define C_ASSERT(Expression) _Static_assert((Expression), #Expression)
#endif
#define MAXUCHAR UINT8_MAX
#define __dsb(Barrier) TestDsb(Barrier)

VOID KeQuerySystemTimePrecise(LARGE_INTEGER *);
UCHAR READ_REGISTER_UCHAR(volatile UCHAR *);
VOID WRITE_REGISTER_UCHAR(volatile UCHAR *, UCHAR);
VOID TestDsb(unsigned);

typedef void *WDFQUEUE, *WDFREQUEST;
typedef VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(WDFQUEUE, WDFREQUEST, size_t, size_t, ULONG);
typedef enum { WdfIoQueueDispatchSequential = 1, WdfIoQueueDispatchParallel, WdfIoQueueDispatchManual } WDF_IO_QUEUE_DISPATCH_TYPE;
typedef struct {
    BOOLEAN PowerManaged, DefaultQueue;
    EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL *EvtIoDeviceControl;
    WDF_IO_QUEUE_DISPATCH_TYPE DispatchType;
} WDF_IO_QUEUE_CONFIG;
typedef struct {
    BOOLEAN Removable;
    BOOLEAN SurpriseRemovalOK;
    BOOLEAN EjectSupported;
    ULONG Address;
    ULONG UINumber;
} WDF_DEVICE_PNP_CAPABILITIES;
#define WdfFalse FALSE
#define WdfTrue TRUE
#define WdfUseDefault 2
#define WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(Config, Dispatch) \
    (*(Config) = (WDF_IO_QUEUE_CONFIG){.PowerManaged = TRUE, .DefaultQueue = TRUE, .DispatchType = (Dispatch)})
#define WDF_IO_QUEUE_CONFIG_INIT(Config, Dispatch) \
    (*(Config) = (WDF_IO_QUEUE_CONFIG){.PowerManaged = TRUE, .DispatchType = (Dispatch)})
#define WDF_DEVICE_PNP_CAPABILITIES_INIT(Capabilities) memset((Capabilities), 0, sizeof(*(Capabilities)))

typedef enum { PowerSystemUnspecified, PowerSystemWorking, PowerSystemSleeping1, PowerSystemSleeping2,
               PowerSystemSleeping3, PowerSystemHibernate, PowerSystemShutdown, PowerSystemMaximum } SYSTEM_POWER_STATE;
typedef enum { PowerDeviceUnspecified, PowerDeviceD0, PowerDeviceD1, PowerDeviceD2, PowerDeviceD3,
               PowerDeviceMaximum } DEVICE_POWER_STATE;
typedef struct {
    UCHAR DeviceD1, DeviceD2, WakeFromD0, WakeFromD1, WakeFromD2, WakeFromD3;
    DEVICE_POWER_STATE DeviceState[PowerSystemMaximum];
} WDF_DEVICE_POWER_CAPABILITIES;
static inline VOID WDF_DEVICE_POWER_CAPABILITIES_INIT(WDF_DEVICE_POWER_CAPABILITIES *Caps)
{
    *Caps = (WDF_DEVICE_POWER_CAPABILITIES){WdfUseDefault, WdfUseDefault, WdfUseDefault, WdfUseDefault,
                                            WdfUseDefault, WdfUseDefault, {0}};
    for (unsigned State = 0; State < PowerSystemMaximum; ++State) Caps->DeviceState[State] = PowerDeviceMaximum;
}
VOID WdfDeviceSetPowerCapabilities(WDFDEVICE, WDF_DEVICE_POWER_CAPABILITIES *);

/* wdm.h and wdmguid.h: the device reset interface. */
typedef INTERFACE *PINTERFACE;
typedef enum { FunctionLevelDeviceReset, PlatformLevelDeviceReset } DEVICE_RESET_TYPE;
typedef NTSTATUS DEVICE_RESET_HANDLER(PVOID, DEVICE_RESET_TYPE, ULONG, PVOID);
#define DEVICE_RESET_INTERFACE_VERSION_1 1
typedef struct {
    USHORT Size, Version;
    PVOID Context;
    PINTERFACE_REFERENCE InterfaceReference;
    PINTERFACE_DEREFERENCE InterfaceDereference;
    DEVICE_RESET_HANDLER *DeviceReset;
    ULONG SupportedResetTypes;
    PVOID Reserved;
    PVOID QueryBusSpecificResetInfo; /* from version 2 on */
} DEVICE_RESET_INTERFACE_STANDARD;
VOID WdfDeviceInterfaceReferenceNoOp(PVOID);
VOID WdfDeviceInterfaceDereferenceNoOp(PVOID);

typedef void *WDFCHILDLIST;
typedef struct { ULONG IdentificationDescriptionSize; } WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER,
    *PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER;
typedef NTSTATUS EVT_WDF_CHILD_LIST_CREATE_DEVICE(WDFCHILDLIST, PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER,
                                                  PWDFDEVICE_INIT);
typedef struct {
    ULONG IdentificationDescriptionSize;
    EVT_WDF_CHILD_LIST_CREATE_DEVICE *EvtChildListCreateDevice;
} WDF_CHILD_LIST_CONFIG;
#define WDF_CHILD_LIST_CONFIG_INIT(Config, Size, Create) (*(Config) = (WDF_CHILD_LIST_CONFIG){(Size), (Create)})
#define WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(Header, Size) \
    ((Header)->IdentificationDescriptionSize = (Size))
VOID WdfFdoInitSetDefaultChildListConfig(PWDFDEVICE_INIT, WDF_CHILD_LIST_CONFIG *, WDF_OBJECT_ATTRIBUTES *);
WDFCHILDLIST WdfFdoGetDefaultChildList(WDFDEVICE);
WDFDEVICE WdfChildListGetDevice(WDFCHILDLIST);
NTSTATUS WdfChildListAddOrUpdateChildDescriptionAsPresent(WDFCHILDLIST,
                                                          PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER, PVOID);
NTSTATUS WdfChildListUpdateChildDescriptionAsMissing(WDFCHILDLIST, PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER);

typedef void *WDFDMAENABLER, *WDFCOMMONBUFFER;
typedef enum { WdfDmaProfileInvalid, WdfDmaProfilePacket } WDF_DMA_PROFILE;
typedef struct { WDF_DMA_PROFILE Profile; size_t MaximumLength; } WDF_DMA_ENABLER_CONFIG;
#define WDF_DMA_ENABLER_CONFIG_INIT(Config, DmaProfile, Maximum) \
    (*(Config) = (WDF_DMA_ENABLER_CONFIG){.Profile = (DmaProfile), .MaximumLength = (Maximum)})
#define FILE_OCTA_ALIGNMENT 7U
VOID WdfDeviceSetAlignmentRequirement(WDFDEVICE, ULONG);
NTSTATUS WdfDmaEnablerCreate(WDFDEVICE, WDF_DMA_ENABLER_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFDMAENABLER *);
NTSTATUS WdfCommonBufferCreate(WDFDMAENABLER, size_t, WDF_OBJECT_ATTRIBUTES *, WDFCOMMONBUFFER *);
PVOID WdfCommonBufferGetAlignedVirtualAddress(WDFCOMMONBUFFER);
PHYSICAL_ADDRESS WdfCommonBufferGetAlignedLogicalAddress(WDFCOMMONBUFFER);
size_t WdfCommonBufferGetLength(WDFCOMMONBUFFER);

PWDFDEVICE_INIT WdfPdoInitAllocate(WDFDEVICE);
NTSTATUS WdfPdoInitAssignDeviceID(PWDFDEVICE_INIT, PUNICODE_STRING);
NTSTATUS WdfPdoInitAddHardwareID(PWDFDEVICE_INIT, PUNICODE_STRING);
NTSTATUS WdfPdoInitAddCompatibleID(PWDFDEVICE_INIT, PUNICODE_STRING);
NTSTATUS WdfPdoInitAssignInstanceID(PWDFDEVICE_INIT, PUNICODE_STRING);
NTSTATUS WdfPdoInitAssignContainerID(PWDFDEVICE_INIT, PUNICODE_STRING);
VOID WdfDeviceInitFree(PWDFDEVICE_INIT);
VOID WdfDeviceSetPnpCapabilities(WDFDEVICE, WDF_DEVICE_PNP_CAPABILITIES *);
NTSTATUS WdfIoQueueCreate(WDFDEVICE, WDF_IO_QUEUE_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFQUEUE *);
NTSTATUS WdfFdoAddStaticChild(WDFDEVICE, WDFDEVICE);
WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE);
WDFDEVICE WdfPdoGetParent(WDFDEVICE);
NTSTATUS WdfRequestForwardToIoQueue(WDFREQUEST, WDFQUEUE);
NTSTATUS WdfIoQueueRetrieveNextRequest(WDFQUEUE, WDFREQUEST *);
int WdfRequestGetRequestorMode(WDFREQUEST);
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST, size_t, PVOID *, size_t *);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST, size_t, PVOID *, size_t *);
VOID WdfRequestComplete(WDFREQUEST, NTSTATUS);
VOID WdfRequestCompleteWithInformation(WDFREQUEST, NTSTATUS, ULONG_PTR);
#endif
