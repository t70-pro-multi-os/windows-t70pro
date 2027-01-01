/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RoleBoard.h"
#include <acpiioct.h>
#include <gpio.h>
#include <reshub.h>
#include <initguid.h>
#include "../MtkGpio/OutputReadyInterface.h"
#include "../Tools/T70Delay.h"

#define ROLE_PHY_ACR5 0x314U
#define ROLE_PHY_CALIBRATING 0x8000U

static NTSTATUS RoleBoardAcpi(ROLE_BOARD *Board, const char Method[4], ULONG *InputValue, ULONG *Value)
{
  ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER Input={0};
  union {
    ACPI_EVAL_OUTPUT_BUFFER Out;
    UCHAR Storage[sizeof(ACPI_EVAL_OUTPUT_BUFFER)+8];
  } Buffer={0};
  ULONG_PTR Bytes=0;
  ULONGLONG Integer=0;
  WDF_MEMORY_DESCRIPTOR In, Out;
  WDF_REQUEST_SEND_OPTIONS Options;
  Input.Signature=InputValue?ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE:ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
  RtlCopyMemory(Input.MethodName,Method,4);
  if (InputValue) Input.IntegerArgument=*InputValue;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&In,&Input,InputValue?sizeof(Input):sizeof(ACPI_EVAL_INPUT_BUFFER));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Out,Buffer.Storage,sizeof(Buffer.Storage));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_SEC(1));
  NTSTATUS Status=WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Board->Device),NULL,
      IOCTL_ACPI_EVAL_METHOD,&In,&Out,&Options,&Bytes);
  if (!NT_SUCCESS(Status)) return Status;
  const ACPI_EVAL_OUTPUT_BUFFER *Reply=&Buffer.Out;
  USHORT Length=Reply->Argument[0].DataLength;
  if (Bytes<sizeof(*Reply)||Bytes>sizeof(Buffer.Storage)||Reply->Length>Bytes||
      Reply->Length<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Length||
      Reply->Signature!=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE||Reply->Count!=1||
      Reply->Argument[0].Type!=ACPI_METHOD_ARGUMENT_INTEGER||
      (Length!=sizeof(ULONG)&&Length!=sizeof(Integer))) return STATUS_DEVICE_CONFIGURATION_ERROR;
  RtlCopyMemory(&Integer,Reply->Argument[0].Data,Length);
  if (Integer>MAXULONG) return STATUS_DEVICE_CONFIGURATION_ERROR;
  *Value=(ULONG)Integer;
  return STATUS_SUCCESS;
}

NTSTATUS RoleBoardPrepare(ROLE_BOARD *Board, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
  ULONGLONG Pins[MtkUsbHubGpioCount]={0};
  PHYSICAL_ADDRESS Mac={0}, Phy={0};
  ULONG Count=WdfCmResourceListGetCount(Translated);
  ULONG Pin=MtkUsbHubGpioMux;
  if (Board->Mac||Board->Phy||WdfCmResourceListGetCount(Raw)!=Count)
    return STATUS_DEVICE_CONFIGURATION_ERROR;

  for (ULONG I=0;I<Count;++I) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR R=WdfCmResourceListGetDescriptor(Raw,I);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR T=WdfCmResourceListGetDescriptor(Translated,I);
    if (!R||!T||R->Type!=T->Type) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (T->Type==CmResourceTypeDevicePrivate) continue;
    if (T->Type==CmResourceTypeConnection) {
      if (Pin>=MtkUsbHubGpioCount||T->u.Connection.Class!=CM_RESOURCE_CONNECTION_CLASS_GPIO||
          T->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_GPIO_IO||
          T->u.Connection.Class!=R->u.Connection.Class||T->u.Connection.Type!=R->u.Connection.Type||
          T->u.Connection.IdLowPart!=R->u.Connection.IdLowPart||
          T->u.Connection.IdHighPart!=R->u.Connection.IdHighPart)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
      ULONGLONG Id=(ULONGLONG)T->u.Connection.IdHighPart<<32|T->u.Connection.IdLowPart;
      if (!Id) return STATUS_DEVICE_CONFIGURATION_ERROR;
      for (ULONG J=MtkUsbHubGpioMux;J<Pin;++J)
        if (Pins[J]==Id) return STATUS_DEVICE_CONFIGURATION_ERROR;
      Pins[Pin++]=Id;
      continue;
    }
    const USHORT Access=CM_RESOURCE_MEMORY_READ_ONLY|CM_RESOURCE_MEMORY_WRITE_ONLY;
    if (T->Type!=CmResourceTypeMemory||(T->Flags&Access)||(R->Flags&Access)||
        R->u.Memory.Start.QuadPart!=T->u.Memory.Start.QuadPart||
        R->u.Memory.Length!=T->u.Memory.Length) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!Mac.QuadPart&&T->u.Memory.Start.QuadPart==MTK_MUSB_PLATFORM_CONTROLLER_BASE&&
        T->u.Memory.Length==MTK_MUSB_PLATFORM_CONTROLLER_BYTES) Mac=T->u.Memory.Start;
    else if (!Phy.QuadPart&&T->u.Memory.Start.QuadPart==MTK_MUSB_PLATFORM_PHY_BASE&&
        T->u.Memory.Length==MTK_MUSB_PLATFORM_PHY_REG_BYTES) Phy=T->u.Memory.Start;
    else return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  if (!Mac.QuadPart||!Phy.QuadPart||Pin!=MtkUsbHubGpioCount) return STATUS_DEVICE_CONFIGURATION_ERROR;
  Board->Mac=MmMapIoSpaceEx(Mac,MTK_MUSB_PLATFORM_CONTROLLER_BYTES,PAGE_READWRITE|PAGE_NOCACHE);
  Board->Phy=MmMapIoSpaceEx(Phy,MTK_MUSB_PLATFORM_PHY_REG_BYTES,PAGE_READWRITE|PAGE_NOCACHE);
  if (!Board->Mac||!Board->Phy) {
    RoleBoardRelease(Board);
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  RtlCopyMemory(Board->Pins,Pins,sizeof(Pins));
  return STATUS_SUCCESS;
}

void RoleBoardRelease(ROLE_BOARD *Board)
{
  for (ULONG I=MtkUsbHubGpioMux;I<MtkUsbHubGpioCount;++I) {
    if (!Board->PinTargets[I]) continue;
    WdfIoTargetClose(Board->PinTargets[I]);
    WdfObjectDelete(Board->PinTargets[I]);
    Board->PinTargets[I]=NULL;
  }
  if (Board->Phy) MmUnmapIoSpace(Board->Phy,MTK_MUSB_PLATFORM_PHY_REG_BYTES);
  if (Board->Mac) MmUnmapIoSpace(Board->Mac,MTK_MUSB_PLATFORM_CONTROLLER_BYTES);
  Board->Phy=Board->Mac=NULL;
  Board->ClockId=0;
  RtlZeroMemory(Board->Pins,sizeof(Board->Pins));
  RtlZeroMemory(&Board->PhyCore,sizeof(Board->PhyCore));
}

int RoleBoardDelay(void *Context, uint32_t Microseconds)
{
  UNREFERENCED_PARAMETER(Context);
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL||Microseconds>10000U) return 0;
  if (Microseconds<=50) {
    KeStallExecutionProcessor(Microseconds);
    return 1;
  }
  LARGE_INTEGER Interval;
  Interval.QuadPart=-(LONGLONG)Microseconds*10;
  return T70DelayThread(KernelMode,FALSE,&Interval)==STATUS_SUCCESS;
}

#define ROLE_MAC_IO(Bits, Type, RegisterType) \
static int RoleMacRead##Bits(void *Context, uint32_t Offset, Type *Value) \
{ \
  ROLE_BOARD *Board=Context; \
  if (!Value||!Board->Mac||Offset>MTK_MUSB_PLATFORM_CONTROLLER_BYTES-sizeof(Type)|| \
      (Offset&(sizeof(Type)-1))) return 0; \
  *Value=READ_REGISTER_##RegisterType((P##RegisterType)(Board->Mac+Offset)); \
  return 1; \
} \
static int RoleMacWrite##Bits(void *Context, uint32_t Offset, Type Value) \
{ \
  ROLE_BOARD *Board=Context; \
  if (!Board->Mac||Offset>MTK_MUSB_PLATFORM_CONTROLLER_BYTES-sizeof(Type)|| \
      (Offset&(sizeof(Type)-1))) return 0; \
  WRITE_REGISTER_##RegisterType((P##RegisterType)(Board->Mac+Offset),Value); \
  return 1; \
}
ROLE_MAC_IO(8,uint8_t,UCHAR)
ROLE_MAC_IO(16,uint16_t,USHORT)
ROLE_MAC_IO(32,uint32_t,ULONG)

static int RoleMacLock(void *Context)
{
  UNREFERENCED_PARAMETER(Context);
  /* The B3 driver's passive gate owns the transaction. There is no child
   * lease or interrupt caller while programming a role. */
  return KeGetCurrentIrql()==PASSIVE_LEVEL;
}

static void RoleMacUnlock(void *Context)
{
  UNREFERENCED_PARAMETER(Context);
}

MTK_MUSB_PLATFORM_IO RoleBoardControllerIo(ROLE_BOARD *Board)
{
  MTK_MUSB_PLATFORM_IO Io={Board,MTK_MUSB_PLATFORM_CONTROLLER_BYTES,
    RoleMacRead8,RoleMacRead16,RoleMacRead32,RoleMacWrite8,RoleMacWrite16,RoleMacWrite32,
    RoleMacLock,RoleMacUnlock};
  return Io;
}

static MTK_USB_PHY_STATUS RolePhyRead(void *Context, uint32_t Offset, uint32_t *Value)
{
  ROLE_BOARD *Board=Context;
  if (!Board->Phy||!Value||Offset>MTK_MUSB_PLATFORM_PHY_REG_BYTES-4||(Offset&3))
    return MtkUsbPhyInvalid;
  *Value=READ_REGISTER_ULONG((PULONG)(Board->Phy+Offset));
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS RolePhyWrite(void *Context, uint32_t Offset, uint32_t Value)
{
  ROLE_BOARD *Board=Context;
  if (!Board->Phy||Offset>MTK_MUSB_PLATFORM_PHY_REG_BYTES-4||(Offset&3)) return MtkUsbPhyInvalid;
  WRITE_REGISTER_ULONG((PULONG)(Board->Phy+Offset),Value);
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS RolePhyTime(void *Context, uint64_t *Value)
{
  UNREFERENCED_PARAMETER(Context);
  ULONGLONG Counter;
  *Value=KeQueryInterruptTimePrecise(&Counter)*100ULL;
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS RolePhyDelay(void *Context, uint32_t Microseconds)
{
  return RoleBoardDelay(Context,Microseconds)?MtkUsbPhySuccess:MtkUsbPhyDelayError;
}

static MTK_USB_PHY_STATUS RolePhyClock(void *Context, MTK_USB_PHY_CLOCK_SLOT Slot, uint8_t *Present)
{
  ROLE_BOARD *Board=Context;
  if (Slot>=MtkUsbPhyClockCount||!Board->ClockId) return MtkUsbPhyClockError;
  /* MCLK and MGON qualify the clock held by the board. The optional Linux
   * clock slots do not represent Windows providers on this machine. */
  *Present=0;
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS RolePhyClockAction(void *Context, MTK_USB_PHY_CLOCK_SLOT Slot)
{
  UNREFERENCED_PARAMETER(Context);
  UNREFERENCED_PARAMETER(Slot);
  return MtkUsbPhyUnsupported;
}

static MTK_USB_PHY_STATUS RolePhyCalibration(void *Context, const char *Name,
                                               uint32_t Mask, uint32_t *Value)
{
  ROLE_BOARD *Board=Context;
  static const char Cell[]=MTK_USB_TPHY_T70_NVMEM_CELL;
  if (Mask!=MTK_USB_TPHY_NVMEM_MASK||
      RtlCompareMemory(Name,Cell,sizeof(Cell))!=sizeof(Cell)) return MtkUsbPhyNvmemError;
  *Value=(Board->Calibration.Acr1>>19)&Mask;
  return MtkUsbPhySuccess;
}

static BOOLEAN RoleBoardCalibration(ROLE_BOARD *Board,MTK_USB_PHY_RESUME_SNAPSHOT *Sample)
{
  if (RolePhyRead(Board,MTK_MUSB_PLATFORM_PHY_ACR1,&Sample->Acr1)!=MtkUsbPhySuccess||
      RolePhyRead(Board,ROLE_PHY_ACR5,&Sample->Acr5)!=MtkUsbPhySuccess||
      RolePhyRead(Board,MTK_MUSB_PLATFORM_PHY_ACR6,&Sample->Acr6)!=MtkUsbPhySuccess||
      (Sample->Acr5&ROLE_PHY_CALIBRATING)) return FALSE;
  Sample->Acr1&=MTK_USB_TPHY_RESUME_ACR1_MASK;
  Sample->Acr5&=MTK_USB_TPHY_RESUME_ACR5_MASK;
  Sample->Acr6&=MTK_USB_TPHY_RESUME_ACR6_MASK;
  return TRUE;
}

static NTSTATUS RoleBoardClock(ROLE_BOARD *Board)
{
  ULONG Clock=0;
  NTSTATUS Status=RoleBoardAcpi(Board,"MCLK",NULL,&Clock);
  if (!NT_SUCCESS(Status)) return Status;
  if (Board->ClockId) {
    if (Clock==Board->ClockId) return STATUS_SUCCESS;
    Status=RoleBoardAcpi(Board,"MGON",&Board->ClockId,&Clock);
    if (!NT_SUCCESS(Status)) return Status;
    return Clock==Board->ClockId?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
  }
  if (!Clock) return STATUS_DEVICE_NOT_READY;
  ULONG Record=0;
  Status=RoleBoardAcpi(Board,"MHRD",NULL,&Record);
  if (!NT_SUCCESS(Status)||Record!=1) return STATUS_DEVICE_NOT_READY;
  MTK_USB_PHY_RESUME_SNAPSHOT Sample,Again;
  ULONG Check=0;
  if (!RoleBoardCalibration(Board,&Sample)||!NT_SUCCESS(RoleBoardAcpi(Board,"MCLK",NULL,&Check))||
      Check!=Clock||!RoleBoardCalibration(Board,&Again)||!RtlEqualMemory(&Sample,&Again,sizeof(Sample)))
    return STATUS_DEVICE_NOT_READY;
  Board->Calibration=Sample;
  Board->ClockId=Clock;
  return STATUS_SUCCESS;
}

NTSTATUS RoleBoardPowerUp(ROLE_BOARD *Board)
{
  NTSTATUS Status=RoleBoardClock(Board);
  if (!NT_SUCCESS(Status)) return Status;
  if (MtkUsbPhyCoreIsPowered(&Board->PhyCore)) return STATUS_SUCCESS;
  MTK_MUSB_PLATFORM_IO Mac=RoleBoardControllerIo(Board);
  if (MtkMusbPlatformCheckQuiescent(&Mac,0)!=MtkMusbPlatformSuccess)
    return STATUS_DEVICE_BUSY;
  if (!MtkUsbPhyCoreIsInitialized(&Board->PhyCore)) {
    Status=RoleBoardPowerDown(Board);
    if (!NT_SUCCESS(Status)) return Status;
    MTK_USB_PHY_CONFIG Config;
    MTK_USB_PHY_IO Io={Board,MTK_MUSB_PLATFORM_PHY_BASE,MTK_MUSB_PLATFORM_PHY_REG_BYTES,
      RolePhyRead,RolePhyWrite,RolePhyTime,RolePhyDelay,RolePhyClock,RolePhyClockAction,
      RolePhyClockAction,RolePhyClockAction,RolePhyClockAction,RolePhyCalibration};
    if (MtkUsbPhyCoreBuildResumeProfile(&Board->Calibration,&Config,&Board->HostTuning)!=MtkUsbPhySuccess)
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (MtkUsbPhyCoreInitialize(&Board->PhyCore,&Io,&Config)!=MtkUsbPhySuccess)
      return STATUS_IO_DEVICE_ERROR;
  }
  return MtkUsbPhyCorePowerOn(&Board->PhyCore)==MtkUsbPhySuccess?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR;
}

NTSTATUS RoleBoardPowerDown(ROLE_BOARD *Board)
{
  if (!Board->PhyCore.Signature) return STATUS_SUCCESS;
  if ((MtkUsbPhyCoreIsPowered(&Board->PhyCore)||Board->PhyCore.PowerCleanupPending)&&
      MtkUsbPhyCorePowerOff(&Board->PhyCore)!=MtkUsbPhySuccess) return STATUS_IO_DEVICE_ERROR;
  return MtkUsbPhyCoreExit(&Board->PhyCore)==MtkUsbPhySuccess?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR;
}

NTSTATUS RoleBoardReadPins(ROLE_BOARD *Board, MTK_MUSB_ROLE_EVIDENCE *Evidence)
{
  static const ULONG Pins[MtkUsbHubGpioCount]={
    MTK_USB_HUB_GPIO_ID_PIN,MTK_USB_HUB_GPIO_MUX_PIN,MTK_USB_HUB_GPIO_USB5V_PIN,MTK_USB_HUB_GPIO_RESET_PIN
  };
  ULONG Sample;
  NTSTATUS Status=RoleBoardAcpi(Board,"RSTA",NULL,&Sample);
  if (!NT_SUCCESS(Status)) return Status;
  for (ULONG I=0;I<MtkUsbHubGpioCount;++I) {
    ULONG Value=(Sample>>(8*I))&0xff;
    Evidence->Gpio[I].Number=Pins[I];
    Evidence->Gpio[I].Mode=Value>>4;
    Evidence->Gpio[I].Direction=(Value>>1)&1;
    Evidence->Gpio[I].PhysicalInput=Value&1;
    if ((Value&0x0c)||Evidence->Gpio[I].Mode!=0||
        Evidence->Gpio[I].Direction!=(I!=MtkUsbHubGpioId)) return STATUS_DEVICE_NOT_READY;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS RoleBoardPinWrite(ROLE_BOARD *Board, MTK_USB_HUB_GPIO Pin, BOOLEAN High)
{
  WDFIOTARGET *Target=&Board->PinTargets[Pin];
  if (!*Target) {
    static const WCHAR Prefix[]=RESOURCE_HUB_DEVICE_NAME_PREFIX;
    static const WCHAR Hex[]=L"0123456789abcdef";
    WCHAR Path[RESOURCE_HUB_PATH_CHARS];
    UNICODE_STRING Name={sizeof(Path)-sizeof(WCHAR),sizeof(Path),Path};
    WDF_IO_TARGET_OPEN_PARAMS Open;
    if (!Board->Pins[Pin]) return STATUS_DEVICE_CONFIGURATION_ERROR;
    RtlCopyMemory(Path,Prefix,sizeof(Prefix)-sizeof(WCHAR));
    for (ULONG I=0;I<RESOURCE_HUB_FILE_CHARS-1;++I) {
      ULONG Shift=(RESOURCE_HUB_FILE_CHARS-2-I)*4;
      Path[ARRAYSIZE(Prefix)-1+I]=Hex[(Board->Pins[Pin]>>Shift)&0xf];
    }
    Path[ARRAYSIZE(Path)-1]=UNICODE_NULL;
    NTSTATUS Status=WdfIoTargetCreate(Board->Device,WDF_NO_OBJECT_ATTRIBUTES,Target);
    if (!NT_SUCCESS(Status)) return Status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&Name,GENERIC_WRITE);
    Status=WdfIoTargetOpen(*Target,&Open);
    if (!NT_SUCCESS(Status)) {
      WdfObjectDelete(*Target);
      *Target=NULL;
      return Status;
    }
  }

  UCHAR Value=High?1:0;
  WDF_MEMORY_DESCRIPTOR In,Out;
  WDF_REQUEST_SEND_OPTIONS Options;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&In,&Value,sizeof(Value));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Out,&Value,sizeof(Value));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_MS(50));
  NTSTATUS Status=WdfIoTargetSendIoctlSynchronously(*Target,NULL,IOCTL_GPIO_WRITE_PINS,&In,&Out,&Options,NULL);
  if (!NT_SUCCESS(Status)) {
    WdfIoTargetClose(*Target);
    WdfObjectDelete(*Target);
    *Target=NULL;
  }
  return Status;
}

static BOOLEAN RoleBoardRouteReady(const MTK_MUSB_ROLE_EVIDENCE *Evidence, MTK_MUSB_ROLE_ROUTE Route)
{
  if (Route!=MtkMusbRoleNoRoute) return MtkMusbRoleVerifyRoute(Evidence,Route)==MtkMusbPlatformSuccess;
  return !Evidence->Gpio[MtkUsbHubGpioMux].PhysicalInput&&
         !Evidence->Gpio[MtkUsbHubGpioUsb5v].PhysicalInput&&
         !Evidence->Gpio[MtkUsbHubGpioReset].PhysicalInput;
}

NTSTATUS RoleBoardRoute(ROLE_BOARD *Board, MTK_MUSB_ROLE_ROUTE Route)
{
  static const MTK_USB_HUB_GPIO On[]={MtkUsbHubGpioMux,MtkUsbHubGpioUsb5v,MtkUsbHubGpioReset};
  static const MTK_USB_HUB_GPIO Off[]={MtkUsbHubGpioReset,MtkUsbHubGpioUsb5v,MtkUsbHubGpioMux};
  BOOLEAN High=Route==MtkMusbRolePogoHub;
  const MTK_USB_HUB_GPIO *Pins=High?On:Off;
  MTK_MUSB_ROLE_EVIDENCE Evidence={0};
  NTSTATUS Status=RoleBoardReadPins(Board,&Evidence);
  if (!NT_SUCCESS(Status)) return Status;
  if (Route!=MtkMusbRoleNoRoute&&Evidence.Gpio[MtkUsbHubGpioId].PhysicalInput==High)
    return STATUS_DEVICE_NOT_READY;
  if (RoleBoardRouteReady(&Evidence,Route)) return STATUS_SUCCESS;

  PZZWSTR Names=NULL;
  Status=IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY,NULL,0,&Names);
  if (!NT_SUCCESS(Status)||!Names) return STATUS_DEVICE_NOT_READY;
  BOOLEAN GpioReady=Names[0]!=UNICODE_NULL;
  ExFreePool(Names);
  if (!GpioReady) return STATUS_DEVICE_NOT_READY;
  for (ULONG I=0;I<ARRAYSIZE(On);++I) {
    MTK_USB_HUB_GPIO Pin=Pins[I];
    if (Evidence.Gpio[Pin].PhysicalInput!=High) {
      Status=RoleBoardPinWrite(Board,Pin,High);
      if (!NT_SUCCESS(Status)) return Status;
      if (High&&I+1<ARRAYSIZE(On)&&!RoleBoardDelay(Board,MTK_USB_HUB_SETTLE_US))
        return STATUS_IO_TIMEOUT;
      Status=RoleBoardReadPins(Board,&Evidence);
      if (!NT_SUCCESS(Status)) return Status;
      if (Evidence.Gpio[Pin].PhysicalInput!=High) return STATUS_IO_DEVICE_ERROR;
    }
    if (High&&Evidence.Gpio[MtkUsbHubGpioId].PhysicalInput) return STATUS_DEVICE_NOT_READY;
  }
  return RoleBoardRouteReady(&Evidence,Route)?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
