/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkGpio"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <gpioclx.h>
#include <acpiioct.h>
#include "Hardware.h"
#include "GpsLnaInterface.h"
#include "HeadsetPinsInterface.h"
#include "ConnPinsInterface.h"
#include "PmicGateInterface.h"
#include <initguid.h>
#include "OutputReadyInterface.h"
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD MgDeviceAdd;
EVT_WDF_DRIVER_UNLOAD MgDriverUnload;
EVT_WDF_DEVICE_PNP_STATE_CHANGE_NOTIFICATION MgPnpStateChange;
GPIO_CLIENT_PREPARE_CONTROLLER MgPrepare;
GPIO_CLIENT_RELEASE_CONTROLLER MgRelease;
GPIO_CLIENT_START_CONTROLLER MgControllerStart;
GPIO_CLIENT_STOP_CONTROLLER MgControllerStop;
GPIO_CLIENT_QUERY_CONTROLLER_BASIC_INFORMATION MgInformation;
GPIO_CLIENT_ENABLE_INTERRUPT MgInterruptEnable;
GPIO_CLIENT_DISABLE_INTERRUPT MgInterruptDisable;
GPIO_CLIENT_MASK_INTERRUPTS MgInterruptMask;
GPIO_CLIENT_UNMASK_INTERRUPT MgInterruptUnmask;
GPIO_CLIENT_QUERY_ACTIVE_INTERRUPTS MgActiveInterrupts;
GPIO_CLIENT_CLEAR_ACTIVE_INTERRUPTS MgClearInterrupts;
GPIO_CLIENT_RECONFIGURE_INTERRUPT MgReconfigure;
GPIO_CLIENT_CONNECT_IO_PINS MgConnectIo;
GPIO_CLIENT_DISCONNECT_IO_PINS MgDisconnectIo;
GPIO_CLIENT_CONNECT_FUNCTION_CONFIG_PINS MgConnectFunctionConfig;
GPIO_CLIENT_DISCONNECT_FUNCTION_CONFIG_PINS MgDisconnectFunctionConfig;
GPIO_CLIENT_READ_PINS_MASK MgReadPins;
GPIO_CLIENT_WRITE_PINS_MASK MgWritePins;
typedef struct MG_INTERFACE_CONTEXT MG_INTERFACE_CONTEXT;
/* Diagnostic record: REG_BINARY value MtkGpioDiag under the MtkGpio service
 * key (RTL_REGISTRY_SERVICES). Little-endian 32-bit fields:
 *   0x00 Version (2)   0x04 Size (560)   0x08 Writes   0x0c Ticks
 *   0x10 Starts        0x14 LastStartStatus             0x18 Flags
 *   0x1c ActiveQueries 0x20 ActiveQueriesWithBits       0x24 UntrackedEnables
 *   0x28 TimerStatus   0x2c SlotCount (8)
 *   0x30 eight 64-byte pin slots, each:
 *     +0x00 Pin (bank*32+number, 0xffffffff unused) +0x04 Mode +0x08 Polarity
 *     +0x0c Enables +0x10 Disables +0x14 Masks +0x18 Unmasks +0x1c Hits
 *     +0x20 Clears +0x24 Reconfigures +0x28 LastEnableStatus +0x2c HwBits
 *     +0x30 Samples +0x34 DinTransitions +0x38 DinHighSamples
 *     +0x3c PendingSamples
 * Ticks counts sampler callbacks since the last arm. Flags: bit0
 * core active, bit1 core suspended, bit2 power transition (no MMIO), bit3
 * timer armed, bit4 HwBits were sampled. A slot is claimed by the first enable
 * of a pin; Mode/Polarity are the KINTERRUPT_MODE/KINTERRUPT_POLARITY of the
 * last enable request and LastEnableStatus its result. Hits counts the pin's
 * bit in successful active-interrupt queries. HwBits is the MG_SNAPSHOT_* view
 * taken when the record is written.
 * Every tick samples each claimed slot through the same read-only snapshot,
 * whether or not the record is written: Samples counts valid snapshots,
 * PendingSamples those with EINT STA set, DinHighSamples those with the GPIO
 * input high, and DinTransitions the input level changes between consecutive
 * valid samples. The PMIC route has no pad and counts no input. These sample
 * counters cover the whole driver lifetime; a power transition skips a tick.
 * The record is written at PASSIVE_LEVEL only: after a failed controller
 * start, at the first tick after arming and then every 15th tick.
 * DIRQL callbacks only update the
 * enable, mask and query counters, with interlocked operations. */
#define MG_DIAG_VERSION 2UL
#define MG_DIAG_SLOTS 8U
#define MG_DIAG_PERIOD 2L
#define MG_DIAG_STEADY_PERIOD 30L
#define MG_DIAG_SAVE_TICKS 15L
#define MG_DIAG_FLAG_ACTIVE 0x01UL
#define MG_DIAG_FLAG_SUSPENDED 0x02UL
#define MG_DIAG_FLAG_TRANSITION 0x04UL
#define MG_DIAG_FLAG_TIMER 0x08UL
#define MG_DIAG_FLAG_SAMPLED 0x10UL
typedef struct {
  volatile LONG Key; /* pin+1, 0 when free */
  volatile LONG Mode,Polarity,Enables,Disables,Masks,Unmasks,Hits,Clears,Reconfigures,LastEnableStatus;
  /* Sampler, passive timer only. LastDin: 0 unknown, 1 low, 2 high. */
  volatile LONG Samples,DinTransitions,DinHighSamples,PendingSamples,LastDin;
} MG_DIAG_PIN;
typedef struct {
  MG_DIAG_PIN Pins[MG_DIAG_SLOTS];
  volatile LONG Writes,Ticks,Starts,LastStartStatus,ActiveQueries,ActiveQueriesWithBits,UntrackedEnables;
  volatile LONG Run; /* 0 disarmed, 1 armed, 2 callback re-arming */
  NTSTATUS TimerStatus;
  WDFTIMER Timer;
} MG_DIAG;
#pragma pack(push,1)
typedef struct {
  ULONG Pin,Mode,Polarity,Enables,Disables,Masks,Unmasks,Hits,Clears,Reconfigures;
  LONG LastEnableStatus;
  ULONG HwBits,Samples,DinTransitions,DinHighSamples,PendingSamples;
} MG_DIAG_PIN_RECORD;
typedef struct {
  ULONG Version,Size,Writes,Ticks,Starts;
  LONG LastStartStatus;
  ULONG Flags,ActiveQueries,ActiveQueriesWithBits,UntrackedEnables;
  LONG TimerStatus;
  ULONG SlotCount;
  MG_DIAG_PIN_RECORD Pins[MG_DIAG_SLOTS];
} MG_DIAG_RECORD;
#pragma pack(pop)
C_ASSERT(sizeof(MG_DIAG_PIN_RECORD)==64 && sizeof(MG_DIAG_RECORD)==560);
C_ASSERT(FIELD_OFFSET(MG_DIAG_RECORD,Pins)==0x30 && FIELD_OFFSET(MG_DIAG_PIN_RECORD,Samples)==0x30);
typedef struct {
  WDFDEVICE Device;
  PUCHAR Registers[MG_SPACES];
  MG_CORE Core;
  uint32_t AeiWakePins[MG_BANKS];
  KMUTEX ConfigurationLock;
  volatile LONG PowerTransition,ActiveDirql;
  BOOLEAN SeenStart;
  MG_INTERFACE_CONTEXT *Interfaces;
  ULONGLONG LnaToken[2],ConnPinsToken,HeadsetToken;
  ULONGLONG PmicGateToken; /* Bank 5 lock, or exclusive controller rundown. */
  PVOID DisplayPowerNotify;
  volatile LONG DisplayOff;
  /* GpioClx writes the first output level before ConnectIoPins. Keep it
   * per physical pin until connect (0 absent, 1 low, 2 high). */
  CHAR InitialOutput[MG_PINS];
  MG_DIAG Diag;
} MG_DEVICE;
typedef struct { MG_DEVICE *Controller; } MG_DIAG_TIMER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MG_DIAG_TIMER_CONTEXT,MgGetDiagTimerContext)
EVT_WDF_TIMER MgDiagTimer;
/* This WDF context outlives GpioClx resource preparation. Gate serializes
 * the other interfaces with release. ReferenceLock also protects Controller
 * publication and PMIC rundown admission. */
struct MG_INTERFACE_CONTEXT {
  WDFDEVICE Device;
  MG_DEVICE *Controller;
  KMUTEX Gate;
  KSPIN_LOCK ReferenceLock;
  EX_RUNDOWN_REF PmicGateRundown;
  ULONGLONG NextToken;
  ULONGLONG PmicGateGeneration; /* Bank 5 lock across one attachment at a time. */
  ULONG References;
  volatile LONG SurpriseRemoved;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MG_INTERFACE_CONTEXT,MgGetInterfaceContext)
static VOID MgAcquireInterfaceLock(MG_INTERFACE_CONTEXT *Q) {
  (void)KeWaitForSingleObject(&Q->Gate,Executive,KernelMode,FALSE,NULL);
}
static VOID MgAcquireConfigurationLock(MG_DEVICE *D) {
  (void)KeWaitForSingleObject(&D->ConfigurationLock,Executive,KernelMode,FALSE,NULL);
}
static VOID MgReleaseConfigurationLock(MG_DEVICE *D) {
  (void)KeReleaseMutex(&D->ConfigurationLock,FALSE);
}
static VOID MgInterfaceReference(PVOID Context) {
  MG_INTERFACE_CONTEXT *Q=Context; KIRQL Irql;
  WdfObjectReference(Q->Device);
  KeAcquireSpinLock(&Q->ReferenceLock,&Irql);
  if (!Q->References++) WdfDeviceSetStaticStopRemove(Q->Device,FALSE);
  KeReleaseSpinLock(&Q->ReferenceLock,Irql);
}
static VOID MgInterfaceDereference(PVOID Context) {
  MG_INTERFACE_CONTEXT *Q=Context; KIRQL Irql;
  KeAcquireSpinLock(&Q->ReferenceLock,&Irql);
  if (!Q->References) { KeReleaseSpinLock(&Q->ReferenceLock,Irql); return; }
  if (!--Q->References) WdfDeviceSetStaticStopRemove(Q->Device,TRUE);
  KeReleaseSpinLock(&Q->ReferenceLock,Irql);
  WdfObjectDereference(Q->Device);
}

static NTSTATUS Convert(MG_STATUS S) {
  switch (S) {
    case MgOk:return STATUS_SUCCESS;
    case MgInvalid:return STATUS_INVALID_PARAMETER;
    case MgNotReady:return STATUS_DEVICE_NOT_READY;
    case MgBusy:return STATUS_DEVICE_BUSY;
    case MgUnsupported:return STATUS_NOT_SUPPORTED;
    default:return STATUS_IO_DEVICE_ERROR;
  }
}
/* No provider MMIO is reachable before start, during rundown, or after detach. */
static NTSTATUS MgLnaOperation(PVOID Context,ULONG Pin,ULONGLONG *Token,
    MTK_GPS_LNA_STATE State,unsigned Operation) {
  MG_INTERFACE_CONTEXT *Q=Context; MG_DEVICE *D; NTSTATUS S; unsigned Index=0;
  ULONGLONG Lease; BOOLEAN DropReference=FALSE;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!Q || !Token) return STATUS_INVALID_PARAMETER;
  if (Operation==0) {
    *Token=0;
    if (Pin!=MTK_GPS_LNA_L1_PIN && Pin!=MTK_GPS_LNA_L5_PIN) return STATUS_INVALID_PARAMETER;
    Index=Pin-MTK_GPS_LNA_L1_PIN;
  } else if (!*Token || (Operation==1 && (unsigned)State>MtkGpsLnaOn)) return STATUS_INVALID_PARAMETER;
  MgAcquireInterfaceLock(Q); D=Q->Controller;
  if (Q->SurpriseRemoved || !D) {
    (void)KeReleaseMutex(&Q->Gate,FALSE); return Q->SurpriseRemoved?STATUS_DEVICE_REMOVED:STATUS_DEVICE_NOT_READY;
  }
  MgAcquireConfigurationLock(D);
  if (!D->SeenStart || D->Core.Suspended || D->PowerTransition || !D->Registers[0] || !D->Registers[1]) {
    S=STATUS_DEVICE_NOT_READY; goto Done;
  }
  if (Operation) {
    if (D->LnaToken[0]==*Token) Index=0;
    else if (D->LnaToken[1]==*Token) Index=1;
    else { S=STATUS_INVALID_PARAMETER; goto Done; }
    Pin=MTK_GPS_LNA_L1_PIN+Index;
  } else if (Q->NextToken==MAXULONGLONG) {
    S=STATUS_INSUFFICIENT_RESOURCES; goto Done;
  }
  GPIO_CLX_AcquireInterruptLock(D,0);
  if (!Operation) S=Convert(MgGpsLnaAcquire(&D->Core,Pin));
  else if (Operation==1) S=Convert(MgGpsLnaSet(&D->Core,Pin,(MG_GPS_LNA_STATE)State));
  else S=Convert(MgDisconnect(&D->Core,Pin,0));
  GPIO_CLX_ReleaseInterruptLock(D,0);
  if (NT_SUCCESS(S)) {
    if (!Operation) {
      Lease=++Q->NextToken; D->LnaToken[Index]=Lease; *Token=Lease;
      /* A lease keeps the provider referenced even if a client drops its
       * interface reference too early. Never release the reference at DIRQL. */
      MgInterfaceReference(Q);
    } else if (Operation==2) {
      D->LnaToken[Index]=0; DropReference=TRUE;
    }
  }
Done:
  MgReleaseConfigurationLock(D); (void)KeReleaseMutex(&Q->Gate,FALSE);
  if (DropReference) MgInterfaceDereference(Q);
  return S;
}
static NTSTATUS MgLnaAcquire(PVOID Context,ULONG Pin,PULONGLONG Token) {
  return MgLnaOperation(Context,Pin,Token,MtkGpsLnaOff,0);
}
static NTSTATUS MgLnaSet(PVOID Context,ULONGLONG Token,MTK_GPS_LNA_STATE State) {
  return MgLnaOperation(Context,0,&Token,State,1);
}
static NTSTATUS MgLnaRelease(PVOID Context,ULONGLONG Token) {
  return MgLnaOperation(Context,0,&Token,MtkGpsLnaOff,2);
}
static NTSTATUS MgHeadsetRoute(PVOID Context,PULONGLONG Token,unsigned Operation) {
  MG_INTERFACE_CONTEXT *Q=Context;
  NTSTATUS Status;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!Q || !Token || (Operation && !*Token)) return STATUS_INVALID_PARAMETER;
  if (!Operation) *Token=0;
  MgAcquireInterfaceLock(Q);
  MG_DEVICE *D=Q->Controller;
  if (Q->SurpriseRemoved || !D) {
    (void)KeReleaseMutex(&Q->Gate,FALSE);
    return Q->SurpriseRemoved?STATUS_DEVICE_REMOVED:STATUS_DEVICE_NOT_READY;
  }
  MgAcquireConfigurationLock(D);
  if (!D->SeenStart || D->PowerTransition || D->Core.Suspended || !D->Registers[0])
    Status=STATUS_DEVICE_NOT_READY;
  else if (Operation && *Token!=D->HeadsetToken) Status=STATUS_INVALID_PARAMETER;
  else if (Operation==4) Status=D->Core.Active?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
  else if (!Operation && (D->HeadsetToken || Q->NextToken==MAXULONGLONG)) Status=STATUS_DEVICE_BUSY;
  else {
    GPIO_CLX_AcquireInterruptLock(D,1);
    if (!Operation) {
      if (D->InitialOutput[46] || D->InitialOutput[47]) Status=STATUS_DEVICE_BUSY;
      else {
        /* Retry isolation if an earlier failed start could not roll back. */
        Status=D->Core.Pin[46].Kind==MG_HEADSET_KIND?Convert(MgHeadsetEnd(&D->Core)):STATUS_SUCCESS;
        if (NT_SUCCESS(Status)) Status=Convert(MgHeadsetBegin(&D->Core));
        if (NT_SUCCESS(Status)) *Token=D->HeadsetToken=++Q->NextToken;
      }
    } else if (Operation==3) {
      Status=Convert(MgHeadsetEnd(&D->Core));
      if (NT_SUCCESS(Status)) D->HeadsetToken=0;
    } else Status=Convert(MgHeadsetMic(&D->Core,Operation-1));
    GPIO_CLX_ReleaseInterruptLock(D,1);
  }
  MgReleaseConfigurationLock(D);
  (void)KeReleaseMutex(&Q->Gate,FALSE);
  return Status;
}
static NTSTATUS MgHeadsetAcquire(PVOID Context,PULONGLONG Token) {
  return MgHeadsetRoute(Context,Token,0);
}
static NTSTATUS MgHeadsetSelect(PVOID Context,ULONGLONG Token,BOOLEAN Swap) {
  return Swap>1?STATUS_INVALID_PARAMETER:MgHeadsetRoute(Context,&Token,1U+Swap);
}
static NTSTATUS MgHeadsetCheck(PVOID Context,ULONGLONG Token) {
  return MgHeadsetRoute(Context,&Token,4);
}
static NTSTATUS MgHeadsetRelease(PVOID Context,ULONGLONG Token) {
  return MgHeadsetRoute(Context,&Token,3);
}
typedef enum { ConnAcquire, ConnRead, ConnWrite, ConnRelease } MG_CONN_OPERATION;
static NTSTATUS MgConnOperation(PVOID Context,MG_CONN_OPERATION Operation,PULONGLONG Token,
    MTK_CONN_PIN_SPACE Space,ULONG Offset,PULONG Value) {
  MG_INTERFACE_CONTEXT *Q=Context;
  BOOLEAN DropReference=FALSE;
  NTSTATUS Status;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!Q || !Token) return STATUS_INVALID_PARAMETER;
  if (Operation==ConnAcquire) *Token=0;
  else if (!*Token || (Operation==ConnRead && !Value)) return STATUS_INVALID_PARAMETER;

  MgAcquireInterfaceLock(Q);
  MG_DEVICE *D=Q->Controller;
  if (Q->SurpriseRemoved || !D) {
    Status=Q->SurpriseRemoved?STATUS_DEVICE_REMOVED:STATUS_DEVICE_NOT_READY;
    (void)KeReleaseMutex(&Q->Gate,FALSE);
    return Status;
  }
  MgAcquireConfigurationLock(D);
  if (!D->SeenStart || D->PowerTransition || D->Core.Suspended ||
      !D->Registers[MtkConnPinsGpio] || !D->Registers[MtkConnPinsIoCfg]) {
    Status=STATUS_DEVICE_NOT_READY;
  } else if (Operation==ConnAcquire) {
    if (Q->NextToken==MAXULONGLONG) {
      Status=STATUS_INSUFFICIENT_RESOURCES;
    } else {
      Status=Convert(MgConnPinsAcquire(&D->Core));
      if (NT_SUCCESS(Status)) {
        D->ConnPinsToken=++Q->NextToken;
        *Token=D->ConnPinsToken;
        MgInterfaceReference(Q);
      }
    }
  } else if (D->ConnPinsToken!=*Token) {
    Status=STATUS_INVALID_PARAMETER;
  } else if (Operation==ConnRead) {
    uint32_t ReadValue;
    Status=Convert(MgConnPinsRead(&D->Core,Space,Offset,&ReadValue));
    if (NT_SUCCESS(Status)) *Value=ReadValue;
  } else if (Operation==ConnWrite) {
    Status=Convert(MgConnPinsWrite(&D->Core,Space,Offset,*Value));
  } else {
    Status=Convert(MgConnPinsRelease(&D->Core));
    if (NT_SUCCESS(Status)) {
      D->ConnPinsToken=0;
      DropReference=TRUE;
    }
  }
  MgReleaseConfigurationLock(D);
  (void)KeReleaseMutex(&Q->Gate,FALSE);
  if (DropReference) MgInterfaceDereference(Q);
  return Status;
}
static NTSTATUS MgConnAcquire(PVOID Context,PULONGLONG Token) {
  return MgConnOperation(Context,ConnAcquire,Token,0,0,NULL);
}
static NTSTATUS MgConnRead(PVOID Context,ULONGLONG Token,MTK_CONN_PIN_SPACE Space,
    ULONG Offset,PULONG Value) {
  return MgConnOperation(Context,ConnRead,&Token,Space,Offset,Value);
}
static NTSTATUS MgConnWrite(PVOID Context,ULONGLONG Token,MTK_CONN_PIN_SPACE Space,
    ULONG Offset,ULONG Value) {
  return MgConnOperation(Context,ConnWrite,&Token,Space,Offset,&Value);
}
static NTSTATUS MgConnRelease(PVOID Context,ULONGLONG Token) {
  return MgConnOperation(Context,ConnRelease,&Token,0,0,NULL);
}
/* Capture the GpioClx context and pin its lifetime before releasing the short
 * publication lock. Gate callers can be preempted at PASSIVE_LEVEL, so power
 * transitions wait on this reference independently of the DIRQL drain. */
static NTSTATUS MgPinPmicController(MG_INTERFACE_CONTEXT *Q,MG_DEVICE **Controller) {
  MG_DEVICE *D;
  KIRQL Irql;
  NTSTATUS Status=STATUS_DEVICE_NOT_READY;
  KeAcquireSpinLock(&Q->ReferenceLock,&Irql);
  D=Q->Controller;
  if (Q->SurpriseRemoved) Status=STATUS_DEVICE_REMOVED;
  else if (D && !InterlockedCompareExchange(&D->PowerTransition,0,0) &&
      ExAcquireRundownProtection(&Q->PmicGateRundown)) {
    *Controller=D;
    Status=STATUS_SUCCESS;
  }
  KeReleaseSpinLock(&Q->ReferenceLock,Irql);
  return Status;
}

static NTSTATUS MgPmicGateOperation(PVOID Context,BOOLEAN Acquire,PULONGLONG Token) {
  MG_INTERFACE_CONTEXT *Q=Context;
  MG_DEVICE *D;
  ULONGLONG Lease;
  NTSTATUS Status;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if (!Q || !Token) return STATUS_INVALID_PARAMETER;
  if (Acquire) {
    *Token=0;
    Lease=0;
  } else {
    Lease=*Token;
    if (!Lease) return STATUS_INVALID_PARAMETER;
  }

  KeEnterCriticalRegion();
  Status=MgPinPmicController(Q,&D);
  if (!NT_SUCCESS(Status)) {
    KeLeaveCriticalRegion();
    return Status;
  }

  /* GpioClx takes its interrupt lock from PASSIVE_LEVEL. Serialize the
   * route state and token with enable, disable, and the bank ISR. */
  GPIO_CLX_AcquireInterruptLock(D,MG_PMIC_IRQ_BANK);
  if (InterlockedCompareExchange(&Q->SurpriseRemoved,0,0)) Status=STATUS_DEVICE_REMOVED;
  else if (InterlockedCompareExchange(&D->PowerTransition,0,0) ||
      !D->SeenStart || !D->Core.Active || !D->Core.PmicInterrupt.Saved)
    Status=STATUS_DEVICE_NOT_READY;
  else if (Acquire && D->PmicGateToken) Status=STATUS_DEVICE_BUSY;
  else if (Acquire && Q->PmicGateGeneration==MAXULONGLONG) Status=STATUS_INSUFFICIENT_RESOURCES;
  else if (!Acquire && D->PmicGateToken!=Lease) Status=STATUS_INVALID_PARAMETER;
  else {
    Status=Convert(MgPmicQuarantine(&D->Core,Acquire));
    if (NT_SUCCESS(Status)) {
      if (Acquire) Lease=D->PmicGateToken=++Q->PmicGateGeneration;
      else D->PmicGateToken=0;
    }
  }
  GPIO_CLX_ReleaseInterruptLock(D,MG_PMIC_IRQ_BANK);
  ExReleaseRundownProtection(&Q->PmicGateRundown);
  KeLeaveCriticalRegion();
  if (Acquire && NT_SUCCESS(Status)) *Token=Lease;
  return Status;
}
static NTSTATUS NTAPI MgPmicGateAcquire(PVOID Context,PULONGLONG Token) {
  return MgPmicGateOperation(Context,TRUE,Token);
}
static NTSTATUS NTAPI MgPmicGateRelease(PVOID Context,ULONGLONG Token) {
  return MgPmicGateOperation(Context,FALSE,&Token);
}
static MG_STATUS RegisterRead(void *Context,unsigned Space,unsigned Offset,uint32_t *Value) {
  MG_DEVICE *D=Context;
  if (Space>=MG_SPACES || !D->Registers[Space] || !Value || (Offset&3U) || Offset>MG_MMIO_LENGTH-4) return MgInvalid;
  *Value=READ_REGISTER_ULONG((PULONG)(D->Registers[Space]+Offset)); return MgOk;
}
static MG_STATUS RegisterWrite(void *Context,unsigned Space,unsigned Offset,uint32_t Value) {
  MG_DEVICE *D=Context;
  if (Space>=MG_SPACES || !D->Registers[Space] || (Offset&3U) || Offset>MG_MMIO_LENGTH-4) return MgInvalid;
  WRITE_REGISTER_ULONG((PULONG)(D->Registers[Space]+Offset),Value); return MgOk;
}
static VOID CopyAcpiIntegerBytes(PVOID Destination,const __unaligned UCHAR *Source,ULONG Bytes) {
  UCHAR *Output=(UCHAR *)Destination;
  ULONG Index;
  for (Index=0;Index<Bytes;Index++) Output[Index]=Source[Index];
}
static BOOLEAN MgFirmwareInteger32(PACPI_METHOD_ARGUMENT Argument,PULONG Value) {
  ULONGLONG Wide;
  if(!Argument||!Value||Argument->Type!=ACPI_METHOD_ARGUMENT_INTEGER) return FALSE;
  if(Argument->DataLength==sizeof(ULONG)) { CopyAcpiIntegerBytes(Value,Argument->Data,sizeof(*Value)); return TRUE; }
  if(Argument->DataLength!=sizeof(ULONGLONG)) return FALSE;
  CopyAcpiIntegerBytes(&Wide,Argument->Data,sizeof(Wide));
  if(Wide>MAXULONG) return FALSE;
  *Value=(ULONG)Wide; return TRUE;
}
static NTSTATUS MgEvaluateFirmware(WDFDEVICE Device,const char Name[4],PVOID Storage,ULONG Bytes) {
  PACPI_EVAL_OUTPUT_BUFFER Out=Storage;
  const ULONG ArgumentOffset=FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data);
  ACPI_EVAL_INPUT_BUFFER In={0};
  WDF_MEMORY_DESCRIPTOR Input,Output; WDF_REQUEST_SEND_OPTIONS Options;
  ULONG_PTR Returned=0;
  NTSTATUS S;
  In.Signature=ACPI_EVAL_INPUT_BUFFER_SIGNATURE; RtlCopyMemory(In.MethodName,Name,4);
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input,&In,sizeof(In));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output,Storage,Bytes);
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_SEC(2));
  S=WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Device),NULL,
      IOCTL_ACPI_EVAL_METHOD,&Input,&Output,&Options,&Returned);
  if (!NT_SUCCESS(S)) return S;
  if (Returned<ArgumentOffset || Returned>Bytes ||
      Out->Signature!=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count!=1 ||
      Out->Length>Returned || Out->Length<ArgumentOffset+Out->Argument[0].DataLength)
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  return STATUS_SUCCESS;
}
static NTSTATUS ReadyMethod(WDFDEVICE Device) {
  union {
    ACPI_EVAL_OUTPUT_BUFFER Out;
    UCHAR Bytes[FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+sizeof(ULONGLONG)];
  } Storage={0};
  ULONG Value;
  NTSTATUS S=MgEvaluateFirmware(Device,"GRDY",Storage.Bytes,sizeof(Storage));
  if (!NT_SUCCESS(S)) return S;
  if (!MgFirmwareInteger32(&Storage.Out.Argument[0],&Value)) return STATUS_DEVICE_CONFIGURATION_ERROR;
  return Value==1?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}

static ULONG MgResourceWord(const UCHAR *Bytes) {
  return (ULONG)Bytes[0] | ((ULONG)Bytes[1]<<8);
}

/* _AEI is a ResourceTemplate of GPIO interrupt connections. Honor only
 * exclusive, wake-capable physical EINTs on this controller. A malformed
 * template grants no wake pins, including connections before the error. */
static BOOLEAN MgDecodeAeiWakePins(const UCHAR *Data,ULONG Bytes,uint32_t WakePins[MG_BANKS]) {
  static const char Controller[]="\\_SB.GPO0";
  uint32_t Candidate[MG_BANKS]={0};
  while (Bytes>=2) {
    ULONG Size,Pins,Source,Flags;
    if (Data[0]==0x79) {
      if (Bytes!=2) return FALSE;
      RtlCopyMemory(WakePins,Candidate,sizeof(Candidate));
      return TRUE;
    }
    if (Bytes<23 || Data[0]!=0x8c || Data[3]!=1 || Data[4]!=0 ||
        (MgResourceWord(Data+5)&~1U)) return FALSE;
    Size=3+MgResourceWord(Data+1);
    Pins=MgResourceWord(Data+14);
    Source=MgResourceWord(Data+17);
    if (Size>Bytes || Pins<23 || Source>Size || Source<Pins+2 || ((Source-Pins)&1))
      return FALSE;
    if (Data[16]!=0 || Size-Source<sizeof(Controller) ||
        !RtlEqualMemory(Data+Source,Controller,sizeof(Controller)))
      return FALSE;
    Flags=MgResourceWord(Data+7);
    if ((Flags&~0x1fU) || (Flags&6U)==6U) return FALSE;
    if ((Flags&0x18)==0x10) {
      for (;Pins<Source;Pins+=2) {
        ULONG Pin=MgResourceWord(Data+Pins);
        if (Pin<MG_IRQ_PINS) Candidate[Pin/32U]|=1U<<(Pin%32U);
      }
    }
    Data+=Size;
    Bytes-=Size;
  }
  return FALSE;
}

static VOID MgReadAeiWakePins(MG_DEVICE *D) {
  union {
    ACPI_EVAL_OUTPUT_BUFFER Out;
    UCHAR Bytes[256];
  } Storage={0};
  ACPI_METHOD_ARGUMENT *Argument=&Storage.Out.Argument[0];

  RtlZeroMemory(D->AeiWakePins,sizeof(D->AeiWakePins));
  if (NT_SUCCESS(MgEvaluateFirmware(D->Device,"_AEI",Storage.Bytes,sizeof(Storage))) &&
      Argument->Type==ACPI_METHOD_ARGUMENT_BUFFER)
    (void)MgDecodeAeiWakePins(Argument->Data,Argument->DataLength,D->AeiWakePins);
}
static VOID Unmap(MG_DEVICE *D) {
  unsigned I;
  for (I=0;I<MG_SPACES;I++) if (D->Registers[I]) {
    MmUnmapIoSpace(D->Registers[I],MG_MMIO_LENGTH); D->Registers[I]=NULL;
  }
}
/* DIRQL callbacks cannot wait on ConfigurationLock. This rundown gate stops
 * new callbacks and drains in-flight ones before a PASSIVE power transition. */
static BOOLEAN EnterDirql(MG_DEVICE *D) {
  if (InterlockedCompareExchange(&D->PowerTransition,0,0)) return FALSE;
  InterlockedIncrement(&D->ActiveDirql);
  if (InterlockedCompareExchange(&D->PowerTransition,0,0)) {
    InterlockedDecrement(&D->ActiveDirql); return FALSE;
  }
  return TRUE;
}
static VOID LeaveDirql(MG_DEVICE *D) { InterlockedDecrement(&D->ActiveDirql); }
static VOID BeginTransition(MG_DEVICE *D) {
  MG_INTERFACE_CONTEXT *Q=D->Interfaces;
  KIRQL Irql;
  KeAcquireSpinLock(&Q->ReferenceLock,&Irql);
  InterlockedExchange(&D->PowerTransition,1);
  KeReleaseSpinLock(&Q->ReferenceLock,Irql);
  ExWaitForRundownProtectionRelease(&Q->PmicGateRundown);
  /* PowerTransition keeps admission closed until the controller is ready. */
  ExReInitializeRundownProtection(&Q->PmicGateRundown);
  while (InterlockedCompareExchange(&D->ActiveDirql,0,0))
    KeStallExecutionProcessor(1);
  RtlZeroMemory(D->InitialOutput,sizeof(D->InitialOutput));
}
static VOID EndTransition(MG_DEVICE *D) { InterlockedExchange(&D->PowerTransition,0); }
/* Counter helpers: interlocked operations only, safe at DIRQL. */
static MG_DIAG_PIN *MgDiagFind(MG_DEVICE *D,unsigned Pin) {
  unsigned I;
  for (I=0;I<MG_DIAG_SLOTS;I++) if (D->Diag.Pins[I].Key==(LONG)Pin+1) return &D->Diag.Pins[I];
  return NULL;
}
static MG_DIAG_PIN *MgDiagClaim(MG_DEVICE *D,unsigned Pin,KINTERRUPT_MODE Mode,KINTERRUPT_POLARITY Polarity) {
  unsigned I; LONG Prev; MG_DIAG_PIN *T=MgDiagFind(D,Pin);
  for (I=0;!T && I<MG_DIAG_SLOTS;I++) {
    Prev=InterlockedCompareExchange(&D->Diag.Pins[I].Key,(LONG)Pin+1,0);
    if (!Prev || Prev==(LONG)Pin+1) T=&D->Diag.Pins[I];
  }
  if (!T) { InterlockedIncrement(&D->Diag.UntrackedEnables); return NULL; }
  InterlockedExchange(&T->Mode,(LONG)Mode); InterlockedExchange(&T->Polarity,(LONG)Polarity);
  InterlockedIncrement(&T->Enables);
  return T;
}
typedef enum { MgDiagMasks, MgDiagHits, MgDiagClears } MG_DIAG_BANK_COUNTER;
static VOID MgDiagCountBank(MG_DEVICE *D,unsigned Bank,ULONG64 Bits,MG_DIAG_BANK_COUNTER Which) {
  unsigned I; LONG Key; MG_DIAG_PIN *T;
  if (!Bits) return;
  for (I=0;I<MG_DIAG_SLOTS;I++) {
    T=&D->Diag.Pins[I]; Key=T->Key;
    if (!Key || (ULONG)(Key-1)/32U!=Bank || !(Bits&(1ULL<<((ULONG)(Key-1)%32U)))) continue;
    InterlockedIncrement(Which==MgDiagMasks?&T->Masks:Which==MgDiagHits?&T->Hits:&T->Clears);
  }
}
/* One valid sample of a claimed slot. Called from the passive timer only. */
static VOID MgDiagCountSample(MG_DIAG_PIN *T,uint32_t Bits) {
  LONG Din,Previous;
  InterlockedIncrement(&T->Samples);
  if (Bits&MG_SNAPSHOT_PENDING) InterlockedIncrement(&T->PendingSamples);
  if (Bits&MG_SNAPSHOT_NO_PAD) return;
  Din=(Bits&MG_SNAPSHOT_INPUT)?2:1;
  if (Din==2) InterlockedIncrement(&T->DinHighSamples);
  Previous=InterlockedExchange(&T->LastDin,Din);
  if (Previous && Previous!=Din) InterlockedIncrement(&T->DinTransitions);
}
/* PASSIVE_LEVEL only (skipped otherwise). Hardware bits are sampled through
 * the DIRQL rundown gate, so no MMIO happens during a power transition. Count
 * adds the snapshot of every claimed slot to its sample counters; Write
 * stores the record. Each slot is read once for both. */
static VOID MgDiagUpdate(MG_DEVICE *D,BOOLEAN Count,BOOLEAN Write) {
  MG_DIAG_RECORD R; unsigned I; LONG Key; BOOLEAN Sample; uint32_t Bits;
  if (KeGetCurrentIrql()!=PASSIVE_LEVEL) return;
  RtlZeroMemory(&R,sizeof(R));
  Sample=EnterDirql(D);
  for (I=0;I<MG_DIAG_SLOTS;I++) {
    MG_DIAG_PIN *T=&D->Diag.Pins[I]; MG_DIAG_PIN_RECORD *P=&R.Pins[I];
    Key=T->Key; Bits=0;
    if (Sample && Key && MgSnapshotInterrupt(&D->Core,(unsigned)(Key-1),&Bits)!=MgOk) Bits=0;
    if (Count && (Bits&MG_SNAPSHOT_VALID)) MgDiagCountSample(T,Bits);
    P->Pin=Key?(ULONG)(Key-1):MAXULONG;
    P->Mode=(ULONG)T->Mode; P->Polarity=(ULONG)T->Polarity;
    P->Enables=(ULONG)T->Enables; P->Disables=(ULONG)T->Disables;
    P->Masks=(ULONG)T->Masks; P->Unmasks=(ULONG)T->Unmasks; P->Hits=(ULONG)T->Hits;
    P->Clears=(ULONG)T->Clears; P->Reconfigures=(ULONG)T->Reconfigures;
    P->LastEnableStatus=T->LastEnableStatus; P->HwBits=Bits;
    P->Samples=(ULONG)T->Samples; P->DinTransitions=(ULONG)T->DinTransitions;
    P->DinHighSamples=(ULONG)T->DinHighSamples; P->PendingSamples=(ULONG)T->PendingSamples;
  }
  if (Sample) LeaveDirql(D);
  if (!Write) return;
  R.Version=MG_DIAG_VERSION; R.Size=sizeof(R); R.SlotCount=MG_DIAG_SLOTS;
  R.Writes=(ULONG)InterlockedIncrement(&D->Diag.Writes);
  R.Ticks=(ULONG)D->Diag.Ticks; R.Starts=(ULONG)D->Diag.Starts;
  R.LastStartStatus=D->Diag.LastStartStatus; R.TimerStatus=D->Diag.TimerStatus;
  R.ActiveQueries=(ULONG)D->Diag.ActiveQueries;
  R.ActiveQueriesWithBits=(ULONG)D->Diag.ActiveQueriesWithBits;
  R.UntrackedEnables=(ULONG)D->Diag.UntrackedEnables;
  if (D->Core.Active) R.Flags|=MG_DIAG_FLAG_ACTIVE;
  if (D->Core.Suspended) R.Flags|=MG_DIAG_FLAG_SUSPENDED;
  if (InterlockedCompareExchange(&D->PowerTransition,0,0)) R.Flags|=MG_DIAG_FLAG_TRANSITION;
  if (InterlockedCompareExchange(&D->Diag.Run,0,0)) R.Flags|=MG_DIAG_FLAG_TIMER;
  if (Sample) R.Flags|=MG_DIAG_FLAG_SAMPLED;
  (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES,L"MtkGpio",L"MtkGpioDiag",REG_BINARY,&R,sizeof(R));
}
/* Writes the record without adding a sample (failed controller start). */
static VOID MgDiagWrite(MG_DEVICE *D) { MgDiagUpdate(D,FALSE,TRUE); }
/* Passive WDF timer, re-armed only from here; stopped only by MgDiagDisarm.
 * Sample startup and wake at two seconds for the first 30 s. Once
 * settled, sample every 30 s and publish every 15 samples. Interrupt
 * handling keeps its own per-pin counters throughout. */
VOID MgDiagTimer(WDFTIMER Timer) {
  MG_DEVICE *D=MgGetDiagTimerContext(Timer)->Controller; LONG Ticks;
  if (!D || !InterlockedCompareExchange(&D->Diag.Run,0,0)) return;
  Ticks=InterlockedIncrement(&D->Diag.Ticks);
  MgDiagUpdate(D,TRUE,Ticks==1 || !(Ticks%MG_DIAG_SAVE_TICKS));
  if (InterlockedCompareExchange(&D->Diag.Run,2,1)==1) {
    LONG Period=Ticks<MG_DIAG_SAVE_TICKS?MG_DIAG_PERIOD:MG_DIAG_STEADY_PERIOD;
    (VOID)WdfTimerStart(Timer,WDF_REL_TIMEOUT_IN_SEC(Period));
    InterlockedExchange(&D->Diag.Run,1);
  }
}
static VOID MgDiagArm(MG_DEVICE *D);
static VOID MgDiagDisarm(MG_DEVICE *D,BOOLEAN Wait);

#ifndef RtlWriteRegistryValue
/* GUID_CONSOLE_DISPLAY_STATE: pause the diagnostic timer while the
 * display is off (Modern Standby) so GPO0 causes zero background wakeups. */
static const GUID MgGuidConsoleDisplayState =
  {0x6fe69556,0x704a,0x47a0,{0x8f,0x24,0xc2,0x8d,0x93,0x6f,0xda,0x47}};

static NTSTATUS MgDisplayPowerCallback(LPCGUID SettingGuid,PVOID Value,ULONG ValueLength,PVOID Context) {
  MG_DEVICE *D=Context;
  if (!D || !SettingGuid || !Value || ValueLength<sizeof(ULONG) ||
      !RtlEqualMemory(SettingGuid,&MgGuidConsoleDisplayState,sizeof(GUID)))
    return STATUS_SUCCESS;
  if (*(const ULONG *)Value==0) {
    InterlockedExchange(&D->DisplayOff,1);
    MgDiagDisarm(D,FALSE);
  } else {
    InterlockedExchange(&D->DisplayOff,0);
    if (D->Core.Active && !D->Core.Suspended &&
        !InterlockedCompareExchange(&D->PowerTransition,0,0))
      MgDiagArm(D);
  }
  return STATUS_SUCCESS;
}
#endif

/* PASSIVE_LEVEL, never from the timer callback. */
static VOID MgDiagPrepare(MG_DEVICE *D,WDFDEVICE Device) {
  WDF_TIMER_CONFIG Config; WDF_OBJECT_ATTRIBUTES A; WDFTIMER Timer;
  if (D->Diag.Timer) return;
  WDF_TIMER_CONFIG_INIT(&Config,MgDiagTimer);
  Config.AutomaticSerialization=FALSE;
  Config.TolerableDelay=TolerableDelayUnlimited;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,MG_DIAG_TIMER_CONTEXT);
  A.ParentObject=Device; A.ExecutionLevel=WdfExecutionLevelPassive;
  D->Diag.TimerStatus=WdfTimerCreate(&Config,&A,&Timer);
  if (!NT_SUCCESS(D->Diag.TimerStatus)) return;
  MgGetDiagTimerContext(Timer)->Controller=D;
  D->Diag.Timer=Timer;
#ifndef RtlWriteRegistryValue
  (VOID)PoRegisterPowerSettingCallback(NULL,&MgGuidConsoleDisplayState,MgDisplayPowerCallback,D,&D->DisplayPowerNotify);
#endif
}
static VOID MgDiagArm(MG_DEVICE *D) {
  if (!D->Diag.Timer || InterlockedCompareExchange(&D->DisplayOff,0,0)) return;
  /* A repeat display-on notification must not restart the startup window. */
  if (!InterlockedCompareExchange(&D->Diag.Run,1,0)) {
    InterlockedExchange(&D->Diag.Ticks,0);
    (VOID)WdfTimerStart(D->Diag.Timer,WDF_REL_TIMEOUT_IN_SEC(MG_DIAG_PERIOD));
  }
}
/* PASSIVE_LEVEL, never from the timer callback. Only release waits for the
 * callback: it samples behind the DIRQL gate and may be waiting for the
 * registry, and it takes no lock. */
static VOID MgDiagDisarm(MG_DEVICE *D,BOOLEAN Wait) {
  if (!D->Diag.Timer) return;
  while (InterlockedCompareExchange(&D->Diag.Run,0,1)==2) KeStallExecutionProcessor(1);
  (VOID)WdfTimerStop(D->Diag.Timer,Wait);
}
/* GpioClx owns the WDF PnP/power callbacks, and its
 * GPIO_CLX_ProcessAddDevicePreDeviceCreate already fills this DeviceInit's
 * IRP_MJ_PNP preprocess slot (IRP_MN_QUERY_DEVICE_RELATIONS) and IRP_MJ_POWER.
 * KMDF keeps one preprocess slot per major function and rejects a second
 * minor list with STATUS_INVALID_DEVICE_REQUEST, which failed AddDevice.
 * Observe surprise removal through PnP state-entry notifications instead.
 * KMDF delivers EnterState before the state's entry function, so this runs
 * before EvtDeviceSurpriseRemoval and before the D0 exit that calls
 * CLIENT_StopController. Every surprise-removal state of an FDO is listed. */
static const WDF_DEVICE_PNP_STATE MgSurpriseRemovalStates[]={
  WdfDevStatePnpInitSurpriseRemoved,WdfDevStatePnpSurpriseRemove,
  WdfDevStatePnpQueriedSurpriseRemove,WdfDevStatePnpSurpriseRemoveIoStarted,
  WdfDevStatePnpFailedSurpriseRemoved};
VOID MgPnpStateChange(WDFDEVICE Device,PCWDF_DEVICE_PNP_NOTIFICATION_DATA Data) {
  MG_INTERFACE_CONTEXT *Q; MG_DEVICE *D; unsigned Drop=0,I; KIRQL Irql;
  if (!Data || Data->Type!=StateNotificationEnterState) return;
  Q=MgGetInterfaceContext(Device);
  if (!Q) return;
  MgAcquireInterfaceLock(Q);
  KeAcquireSpinLock(&Q->ReferenceLock,&Irql);
  InterlockedExchange(&Q->SurpriseRemoved,TRUE);
  D=Q->Controller;
  KeReleaseSpinLock(&Q->ReferenceLock,Irql);
  if (D) {
    MgAcquireConfigurationLock(D); BeginTransition(D);
    D->Core.Active=0; D->SeenStart=FALSE; D->PmicGateToken=0;
    for (I=0;I<2;I++) if (D->LnaToken[I]) { D->LnaToken[I]=0; Drop++; }
    if (D->ConnPinsToken) { D->ConnPinsToken=0; Drop++; }
    MgReleaseConfigurationLock(D);
  }
  (void)KeReleaseMutex(&Q->Gate,FALSE);
  /* The hardware no longer exists. Do not attempt a pin restore or any MMIO. */
  while (Drop) { Drop--; MgInterfaceDereference(Q); }
}
NTSTATUS MgPrepare(WDFDEVICE Device,PVOID Context,WDFCMRESLIST Raw,WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
  MG_DEVICE *D=Context; ULONG I,Mem=0,Irqs=0,Count; PHYSICAL_ADDRESS Bases[MG_SPACES]; MG_IO Io;
  const ULONGLONG Expected[MG_SPACES]={0x10005000ULL,0x1000B000ULL,0x11C30000ULL,0x11D10000ULL,0x11D40000ULL,0x11E20000ULL,0x11E60000ULL,0x11EA0000ULL};
  if (!D) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_DEVICE_STATE);
  for (I=0;I<MG_SPACES;I++) if (D->Registers[I]) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_DEVICE_STATE);
  Count=WdfCmResourceListGetCount(Translated);
  if (WdfCmResourceListGetCount(Raw)!=Count) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
  /* Validate the full _CRS before mapping: GPIO, EINT, all six IOCFG blocks, then one shared parent
   * interrupt resource for each of the six logical 32-pin banks. */
  for (I=0;I<Count;I++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR R=WdfCmResourceListGetDescriptor(Translated,I);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Q=WdfCmResourceListGetDescriptor(Raw,I);
    if (!R || !Q || R->Type!=Q->Type) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    if (R->Type==CmResourceTypeMemory) {
      if (Mem>=MG_SPACES || Irqs || (ULONGLONG)Q->u.Memory.Start.QuadPart!=Expected[Mem] ||
          (ULONGLONG)R->u.Memory.Start.QuadPart!=Expected[Mem] || Q->u.Memory.Length!=MG_MMIO_LENGTH ||
          R->u.Memory.Length!=MG_MMIO_LENGTH) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
      Bases[Mem++]=R->u.Memory.Start;
    } else if (R->Type==CmResourceTypeInterrupt) {
      if (Mem!=MG_SPACES || ++Irqs>MG_BANKS || Q->u.Interrupt.Vector!=276 ||
          (Q->Flags&CM_RESOURCE_INTERRUPT_LATCHED) || (R->Flags&CM_RESOURCE_INTERRUPT_LATCHED) ||
          Q->ShareDisposition!=CmResourceShareShared || R->ShareDisposition!=CmResourceShareShared)
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    } else if (R->Type!=CmResourceTypeDevicePrivate) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
  }
  if (Mem!=MG_SPACES || Irqs!=MG_BANKS) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
  KeInitializeMutex(&D->ConfigurationLock,0);
  D->Device=Device; D->Interfaces=MgGetInterfaceContext(Device);
  if (!D->Interfaces) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_DEVICE_STATE);
  if (D->Interfaces->SurpriseRemoved) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_REMOVED);
  MgDiagPrepare(D,Device);
  InterlockedExchange(&D->PowerTransition,1);
  InterlockedExchange(&D->ActiveDirql,0); D->SeenStart=FALSE;
  for (I=0;I<MG_SPACES;I++) {
    D->Registers[I]=MmMapIoSpaceEx(Bases[I],MG_MMIO_LENGTH,PAGE_READWRITE|PAGE_NOCACHE);
    if (!D->Registers[I]) { Unmap(D); return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES); }
  }
  Io.Context=D; Io.Read=RegisterRead; Io.Write=RegisterWrite;
  {
    NTSTATUS S=Convert(MgInitialize(&D->Core,&Io));
    if (NT_SUCCESS(S)) {
      MG_INTERFACE_CONTEXT *Q=D->Interfaces;
      KIRQL Irql;
      MgAcquireInterfaceLock(Q);
      D->LnaToken[0]=D->LnaToken[1]=0;
      D->HeadsetToken=D->ConnPinsToken=D->PmicGateToken=0;
      KeAcquireSpinLock(&Q->ReferenceLock,&Irql);
      if (Q->SurpriseRemoved) S=STATUS_DEVICE_REMOVED;
      else Q->Controller=D;
      KeReleaseSpinLock(&Q->ReferenceLock,Irql);
      (void)KeReleaseMutex(&Q->Gate,FALSE);
      if (!NT_SUCCESS(S)) Unmap(D);
    }
    return (NTSTATUS)T70_TRACE_RESULT(S);
  }
}
NTSTATUS MgRelease(WDFDEVICE Device,PVOID Context) {
  MG_DEVICE *D=Context; MG_INTERFACE_CONTEXT *Q; unsigned I,Drop=0; KIRQL Irql;
  UNREFERENCED_PARAMETER(Device);
  if (!D || !D->Interfaces) return STATUS_INVALID_PARAMETER;
#ifndef RtlWriteRegistryValue
  if (D->DisplayPowerNotify) {
    (VOID)PoUnregisterPowerSettingCallback(D->DisplayPowerNotify);
    D->DisplayPowerNotify=NULL;
  }
#endif
  MgDiagDisarm(D,TRUE);
  Q=D->Interfaces; MgAcquireInterfaceLock(Q);
  MgAcquireConfigurationLock(D); BeginTransition(D);
  /* GpioClx calls CLIENT_ReleaseController after hardware becomes inaccessible.
   * Pin/IRQ restoration belongs in CLIENT_StopController while D0 is valid;
   * detach and unmap here without another MMIO. */
  D->Core.Active=0; D->SeenStart=FALSE; D->PmicGateToken=0;
  KeAcquireSpinLock(&Q->ReferenceLock,&Irql);
  Q->Controller=NULL;
  KeReleaseSpinLock(&Q->ReferenceLock,Irql);
  for (I=0;I<2;I++) if (D->LnaToken[I]) {
    D->LnaToken[I]=0; Drop++;
  }
  if (D->ConnPinsToken) { D->ConnPinsToken=0; Drop++; }
  Unmap(D);
  MgReleaseConfigurationLock(D); (void)KeReleaseMutex(&Q->Gate,FALSE);
  /* Revoke only the detached lease references; a retained query-interface
   * reference continues to protect its object. */
  while (Drop) { Drop--; MgInterfaceDereference(Q); }
  return STATUS_SUCCESS;
}
static NTSTATUS MgStartController(MG_DEVICE *D,BOOLEAN Restore) {
  NTSTATUS S;
  if (!D->Registers[0] || !D->Registers[1]) return STATUS_DEVICE_NOT_READY;
  MgAcquireConfigurationLock(D);
  if (D->Interfaces->SurpriseRemoved) {
    MgReleaseConfigurationLock(D); return STATUS_DEVICE_REMOVED;
  }
  if (Restore) {
    S=D->SeenStart?ReadyMethod(D->Device):STATUS_DEVICE_NOT_READY;
    if (NT_SUCCESS(S)) S=Convert(MgResume(&D->Core));
    if (NT_SUCCESS(S)) EndTransition(D);
    MgReleaseConfigurationLock(D);
    return S;
  }
  if (D->SeenStart || D->Core.Suspended) {
    MgReleaseConfigurationLock(D); return STATUS_NOT_SUPPORTED;
  }
  BeginTransition(D);
  S=ReadyMethod(D->Device);
  if (NT_SUCCESS(S)) S=Convert(MgStart(&D->Core));
  if (NT_SUCCESS(S)) {
    MgReadAeiWakePins(D);
    D->SeenStart=TRUE;
    EndTransition(D);
  }
  MgReleaseConfigurationLock(D);
  return S;
}
/* GpioClx starts the controller at PASSIVE_LEVEL. A successful start leaves the
 * record to the first timer tick: a hive flush "blocks modifications to all
 * keys" (MSDN, RegFlushKey), and every GPIO client waits for this start. */
NTSTATUS MgControllerStart(PVOID Context,BOOLEAN Restore,WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  MG_DEVICE *D=Context; NTSTATUS S;
  if (!D) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  S=MgStartController(D,Restore);
  InterlockedIncrement(&D->Diag.Starts); InterlockedExchange(&D->Diag.LastStartStatus,S);
  if (NT_SUCCESS(S) && D->Diag.Timer) MgDiagArm(D); else MgDiagWrite(D);
  return (NTSTATUS)T70_TRACE_RESULT(S);
}
NTSTATUS MgControllerStop(PVOID Context,BOOLEAN Save,WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  MG_DEVICE *D=Context; NTSTATUS S; unsigned I,Drop=0;
  if (!D) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
  MgAcquireConfigurationLock(D);
  if (D->Interfaces->SurpriseRemoved) {
    /* The removal flag can be published before its handler takes this lock. */
    BeginTransition(D);
    MgReleaseConfigurationLock(D); return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
  }
  if (!D->Registers[0] || !D->Registers[1]) {
    MgReleaseConfigurationLock(D); return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  }
  BeginTransition(D);
  /* Behind the gate and without the bank lock: in this callback "bank
   * interrupt locks are not available" (MSDN, Interrupt Synchronization for
   * GPIO Controller Drivers). */
  if (D->Core.Pin[46].Kind==MG_HEADSET_KIND) {
    S=Convert(MgHeadsetEnd(&D->Core));
    if (!NT_SUCCESS(S)) {
      EndTransition(D); MgReleaseConfigurationLock(D); return (NTSTATUS)T70_TRACE_RESULT(S);
    }
    D->HeadsetToken=0;
  }
  MgDiagDisarm(D,FALSE);
  if (Save) {
    /* GpioClx's live interrupt masks determine which firmware wake
     * connections are armed. */
    S=Convert(MgSuspend(&D->Core,D->AeiWakePins));
    if (!D->Core.Suspended && D->Core.Active) EndTransition(D);
  } else {
    /* A saved context includes leased pins. A final stop puts them back as
     * inherited and ends their leases, as MgRelease does without hardware. */
    S=Convert(MgStop(&D->Core));
    if (NT_SUCCESS(S)) {
      D->SeenStart=FALSE;
      D->PmicGateToken=0;
      for (I=0;I<2;I++) if (D->LnaToken[I]) { D->LnaToken[I]=0; Drop++; }
      if (D->ConnPinsToken) { D->ConnPinsToken=0; Drop++; }
    }
  }
  MgReleaseConfigurationLock(D);
  while (Drop) { Drop--; MgInterfaceDereference(D->Interfaces); }
  return (NTSTATUS)T70_TRACE_RESULT(S);
}
NTSTATUS MgInformation(PVOID Context,PCLIENT_CONTROLLER_BASIC_INFORMATION Info) {
  UNREFERENCED_PARAMETER(Context);
  if (!Info) return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(Info,sizeof(*Info)); Info->Version=GPIO_CONTROLLER_BASIC_INFORMATION_VERSION;
  Info->Size=sizeof(*Info); Info->TotalPins=MG_TOTAL_PINS; Info->NumberOfPinsPerBank=32;
  Info->Flags.MemoryMappedController=TRUE; Info->Flags.FormatIoRequestsAsMasks=TRUE;
  Info->Flags.EmulateDebouncing=TRUE; Info->Flags.EmulateActiveBoth=TRUE;
  /* EINT stays in D0 during system S0 idle. GpioClx must keep both device
   * and bank idle power management disabled while GPIO wake is armed. */
  return STATUS_SUCCESS;
}
static NTSTATUS Pin(unsigned Bank,unsigned Number,unsigned *Global) {
  if (Bank>=MG_BANKS || Number>=32 || Bank*32U+Number>=MG_PINS) return STATUS_INVALID_PARAMETER;
  *Global=Bank*32U+Number; return STATUS_SUCCESS;
}
static NTSTATUS InterruptPin(unsigned Bank,unsigned Number,unsigned *Global) {
  unsigned N;
  if (!Global || Bank>=MG_BANKS || Number>=32) return STATUS_INVALID_PARAMETER;
  N=Bank*32U+Number;
  if (N>=MG_PINS && N!=MG_PMIC_IRQ_PIN) return STATUS_INVALID_PARAMETER;
  *Global=N; return STATUS_SUCCESS;
}
static NTSTATUS Trigger(KINTERRUPT_MODE Mode,KINTERRUPT_POLARITY Polarity,int *Level,int *High) {
  if ((Mode!=LevelSensitive && Mode!=Latched) ||
      (Polarity!=InterruptActiveHigh && Polarity!=InterruptActiveLow)) return STATUS_NOT_SUPPORTED;
  *Level=Mode==LevelSensitive; *High=Polarity==InterruptActiveHigh; return STATUS_SUCCESS;
}
NTSTATUS MgInterruptEnable(PVOID Context,PGPIO_ENABLE_INTERRUPT_PARAMETERS P) {
  MG_DEVICE *D=Context; unsigned N; int Level,High; NTSTATUS S; MG_DIAG_PIN *T;
  if (!D || !P) return STATUS_INVALID_PARAMETER;
  S=InterruptPin(P->BankId,P->PinNumber,&N); if (!NT_SUCCESS(S)) return S;
  T=MgDiagClaim(D,N,P->InterruptMode,P->Polarity);
  S=Trigger(P->InterruptMode,P->Polarity,&Level,&High);
  if (NT_SUCCESS(S) &&
      (P->Flags.AsULONG || P->PullConfiguration>GPIO_PIN_PULL_CONFIGURATION_NONE || P->VendorDataLength))
    S=STATUS_NOT_SUPPORTED;
  if (NT_SUCCESS(S)) {
    MgAcquireConfigurationLock(D);
    if (D->Interfaces->SurpriseRemoved) S=STATUS_DEVICE_REMOVED;
    else {
      GPIO_CLX_AcquireInterruptLock(D,P->BankId);
      S=Convert(MgEnableEx(&D->Core,N,Level,High,(MG_PULL)P->PullConfiguration));
      GPIO_CLX_ReleaseInterruptLock(D,P->BankId);
    }
    MgReleaseConfigurationLock(D);
  }
  if (T) InterlockedExchange(&T->LastEnableStatus,S);
  return S;
}
NTSTATUS MgInterruptDisable(PVOID Context,PGPIO_DISABLE_INTERRUPT_PARAMETERS P) {
  MG_DEVICE *D=Context; unsigned N; NTSTATUS S;
  if (!D || !P) return STATUS_INVALID_PARAMETER;
  S=InterruptPin(P->BankId,P->PinNumber,&N); if (!NT_SUCCESS(S)) return S;
  if (N!=MG_PMIC_IRQ_PIN && N>=MG_IRQ_PINS) return STATUS_INVALID_PARAMETER;
  { MG_DIAG_PIN *T=MgDiagFind(D,N); if (T) InterlockedIncrement(&T->Disables); }
  MgAcquireConfigurationLock(D);
  /* Nothing is left to undo, and GpioClx bug checks (0x138) on a failed
   * operation of an on-SoC controller. The disconnects below do the same. */
  if (D->Interfaces->SurpriseRemoved) {
    MgReleaseConfigurationLock(D); return STATUS_SUCCESS;
  }
  if ((N==MG_PMIC_IRQ_PIN && !D->Core.PmicInterrupt.Saved) ||
      (N!=MG_PMIC_IRQ_PIN && D->Core.Pin[N].Kind!=3)) {
    MgReleaseConfigurationLock(D); return STATUS_INVALID_PARAMETER;
  }
  GPIO_CLX_AcquireInterruptLock(D,P->BankId);
  S=Convert(MgDisableInterrupt(&D->Core,N));
  if (N==MG_PMIC_IRQ_PIN && NT_SUCCESS(S)) D->PmicGateToken=0;
  GPIO_CLX_ReleaseInterruptLock(D,P->BankId);
  MgReleaseConfigurationLock(D); return S;
}
NTSTATUS MgInterruptUnmask(PVOID Context,PGPIO_ENABLE_INTERRUPT_PARAMETERS P) {
  MG_DEVICE *D=Context; unsigned N; NTSTATUS S;
  if (!D || !P) return STATUS_INVALID_PARAMETER;
  S=InterruptPin(P->BankId,P->PinNumber,&N); if (!NT_SUCCESS(S)) return S;
  { MG_DIAG_PIN *T=MgDiagFind(D,N); if (T) InterlockedIncrement(&T->Unmasks); }
  if (!EnterDirql(D)) return STATUS_DEVICE_NOT_READY;
  S=Convert(MgUnmask(&D->Core,N)); LeaveDirql(D); return S;
}
/* MSDN CLIENT_MaskInterrupts: for a memory-mapped controller it "is expected
 * to always succeed in setting the interrupt mask to the requested value";
 * bug check 0x138 parameter 5 is "An on-Soc GPIO interrupt operation failed".
 * Between stop and start the owned lines are masked and MgResume leaves them
 * masked. GpioClx holds the bank lock for this call, and in the prepare,
 * release, start and stop callbacks bank locks "are not available" (MSDN,
 * Interrupt Synchronization for GPIO Controller Drivers): none of them runs
 * now. Without registers every line is masked or gone. */
NTSTATUS MgInterruptMask(PVOID Context,PGPIO_MASK_INTERRUPT_PARAMETERS P) {
  MG_DEVICE *D=Context; MG_STATUS S=MgNotReady; BOOLEAN Open;
  if (!D || !P) return STATUS_INVALID_PARAMETER;
  P->FailedMask=P->PinMask;
  if (P->PinMask>>32) return STATUS_INVALID_PARAMETER;
  MgDiagCountBank(D,P->BankId,P->PinMask,MgDiagMasks);
  Open=EnterDirql(D);
  if (Open) S=MgMask(&D->Core,P->BankId,(uint32_t)P->PinMask);
  if (S==MgNotReady)
    S=D->Interfaces && !D->Interfaces->SurpriseRemoved && D->Registers[1]?
      MgMaskStopped(&D->Core,P->BankId,(uint32_t)P->PinMask):MgOk;
  if (Open) LeaveDirql(D);
  if (S==MgOk) P->FailedMask=0;
  return Convert(S);
}
NTSTATUS MgActiveInterrupts(PVOID Context,PGPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS P) {
  MG_DEVICE *D=Context; uint32_t Active,Enabled; NTSTATUS S;
  if (!D || !P || P->EnabledMask>>32) return STATUS_INVALID_PARAMETER;
  InterlockedIncrement(&D->Diag.ActiveQueries);
  if (!EnterDirql(D)) return STATUS_DEVICE_NOT_READY;
  S=Convert(MgQuery(&D->Core,P->BankId,(uint32_t)P->EnabledMask,&Active,&Enabled));
  LeaveDirql(D);
  if (NT_SUCCESS(S)) {
    P->ActiveMask=Active;
    if (Active) {
      InterlockedIncrement(&D->Diag.ActiveQueriesWithBits);
      MgDiagCountBank(D,P->BankId,Active,MgDiagHits);
    }
  }
  return S;
}
NTSTATUS MgClearInterrupts(PVOID Context,PGPIO_CLEAR_ACTIVE_INTERRUPTS_PARAMETERS P) {
  MG_DEVICE *D=Context; NTSTATUS S;
  if (!D || !P) return STATUS_INVALID_PARAMETER;
  P->FailedClearMask=P->ClearActiveMask;
  if (P->ClearActiveMask>>32) return STATUS_INVALID_PARAMETER;
  MgDiagCountBank(D,P->BankId,P->ClearActiveMask,MgDiagClears);
  if (!EnterDirql(D)) return STATUS_DEVICE_NOT_READY;
  S=Convert(MgAck(&D->Core,P->BankId,(uint32_t)P->ClearActiveMask));
  LeaveDirql(D); if (NT_SUCCESS(S)) P->FailedClearMask=0; return S;
}
NTSTATUS MgReconfigure(PVOID Context,PGPIO_RECONFIGURE_INTERRUPTS_PARAMETERS P) {
  MG_DEVICE *D=Context; unsigned N; int Level,High; NTSTATUS S;
  if (!D || !P) return STATUS_INVALID_PARAMETER;
  S=InterruptPin(P->BankId,P->PinNumber,&N); if (!NT_SUCCESS(S)) return S;
  S=Trigger(P->InterruptMode,P->Polarity,&Level,&High); if (!NT_SUCCESS(S)) return S;
  if (P->Flags.AsULONG) return STATUS_NOT_SUPPORTED;
  { MG_DIAG_PIN *T=MgDiagFind(D,N); if (T) InterlockedIncrement(&T->Reconfigures); }
  if (!EnterDirql(D)) return STATUS_DEVICE_NOT_READY;
  S=Convert(MgConfigureInterrupt(&D->Core,N,Level,High)); LeaveDirql(D); return S;
}
static NTSTATUS IoPins(MG_DEVICE *D,unsigned Bank,const PIN_NUMBER *Pins,ULONG Count,int Connect,
    int Preserve,int Mode,MG_PULL Pull,const CHAR *Initial) {
  ULONG I,J; unsigned N; NTSTATUS S;
  if (!D || !Pins || !Count || Count>32 || Bank>=MG_BANKS) return STATUS_INVALID_PARAMETER;
  MgAcquireConfigurationLock(D);
  if (D->Interfaces->SurpriseRemoved) { S=Connect?STATUS_DEVICE_REMOVED:STATUS_SUCCESS; goto Done; }
  /* Reject the entire malformed/duplicate request before touching any pin. */
  for (I=0;I<Count;I++) {
    S=Pin(Bank,Pins[I],&N); if (!NT_SUCCESS(S)) goto Done;
    if (Connect && MgConnPinsOwns(&D->Core,N)) { S=STATUS_DEVICE_BUSY; goto Done; }
    MG_PIN *P=&D->Core.Pin[N];
    if (Connect ? (P->Saved && !(Mode==1 && P->Kind==3 && !P->IoAlias &&
            P->Pull==(unsigned)Pull && (D->Core.Owned[N/32U]&(1U<<(N%32U))))) :
        (P->Kind!=1 && P->Kind!=2 && !(P->Kind==3 && P->IoAlias))) {
      S=STATUS_INVALID_PARAMETER; goto Done;
    }
    for (J=0;J<I;J++) if (Pins[I]==Pins[J]) { S=STATUS_INVALID_PARAMETER; goto Done; }
  }
  GPIO_CLX_AcquireInterruptLock(D,(BANK_ID)Bank);
  for (I=0;I<Count;I++) {
    N=Bank*32U+Pins[I];
    int Level=Mode==2?Initial[I]-1:-1;
    S=Convert(Connect?MgConnectWithLevel(&D->Core,N,Mode,Pull,Level):
                      MgDisconnectInputOutput(&D->Core,N,Preserve));
    if (!NT_SUCCESS(S)) break;
  }
  if (!NT_SUCCESS(S) && Connect) {
    /* Include a partly configured current pin if its snapshot was taken. */
    for (J=0;J<=I && J<Count;J++) {
      N=Bank*32U+Pins[J];
      if (D->Core.Pin[N].Saved) {
        if (!D->Core.Pin[N].Kind) (void)MgDisconnect(&D->Core,N,0);
        else if (J<I || D->Core.Pin[N].Kind!=3 || D->Core.Pin[N].IoAlias)
          (void)MgDisconnectInputOutput(&D->Core,N,0);
      }
    }
  }
  GPIO_CLX_ReleaseInterruptLock(D,(BANK_ID)Bank);
Done:
  MgReleaseConfigurationLock(D); return S;
}
NTSTATUS MgConnectIo(PVOID Context,PGPIO_CONNECT_IO_PINS_PARAMETERS P) {
  MG_DEVICE *D=Context;
  CHAR Initial[32];
  if (!D || !P || !P->PinNumberTable || !P->PinCount || P->PinCount>32 ||
      P->BankId>=MG_BANKS) return STATUS_INVALID_PARAMETER;
  /* Consume only the requested pins, even on a rejected connect. */
  for (ULONG I=0;I<P->PinCount;I++) {
    unsigned N;
    NTSTATUS S=Pin(P->BankId,P->PinNumberTable[I],&N);
    if (!NT_SUCCESS(S)) return S;
    Initial[I]=InterlockedExchange8(&D->InitialOutput[N],0);
  }
  if ((P->ConnectMode!=ConnectModeInput && P->ConnectMode!=ConnectModeOutput) ||
      P->PullConfiguration>GPIO_PIN_PULL_CONFIGURATION_NONE ||
      P->DebounceTimeout || P->VendorDataLength || P->ConnectFlags.AsULONG) return STATUS_NOT_SUPPORTED;
  if (P->DriveStrength) return STATUS_NOT_SUPPORTED;
  return IoPins(Context,P->BankId,P->PinNumberTable,P->PinCount,1,0,P->ConnectMode==ConnectModeOutput?2:1,(MG_PULL)P->PullConfiguration,Initial);
}
NTSTATUS MgDisconnectIo(PVOID Context,PGPIO_DISCONNECT_IO_PINS_PARAMETERS P) {
  if (!P || (P->DisconnectFlags.AsULONG&~1U)) return STATUS_INVALID_PARAMETER;
  return IoPins(Context,P->BankId,P->PinNumberTable,P->PinCount,0,P->DisconnectFlags.PreserveConfiguration,0,MgPullDefault,NULL);
}
/* MsftFunctionConfig server. GpioClx has already arbitrated the resource; the
 * core still refuses pins held by GPIO, interrupt, LNA or CONN owners. */
static NTSTATUS FunctionPins(MG_DEVICE *D,unsigned Bank,const PIN_NUMBER *Pins,ULONG Count,int Connect,
    unsigned Function,MG_PULL Pull,int Drive) {
  ULONG I,J; unsigned N; NTSTATUS S;
  if (!D || !Pins || !Count || Count>32 || Bank>=MG_BANKS) return STATUS_INVALID_PARAMETER;
  MgAcquireConfigurationLock(D);
  if (D->Interfaces->SurpriseRemoved) { S=Connect?STATUS_DEVICE_REMOVED:STATUS_SUCCESS; goto Done; }
  /* Reject the entire malformed/duplicate request before touching any pin. */
  for (I=0;I<Count;I++) {
    MG_PIN *P;
    S=Pin(Bank,Pins[I],&N); if (!NT_SUCCESS(S)) goto Done;
    P=&D->Core.Pin[N];
    if (Connect ? (MgConnPinsOwns(&D->Core,N) || P->Saved || P->Kind) :
        (!P->Saved || P->Kind!=MG_FUNCTION_KIND)) {
      S=Connect?STATUS_DEVICE_BUSY:STATUS_INVALID_PARAMETER; goto Done;
    }
    for (J=0;J<I;J++) if (Pins[I]==Pins[J]) { S=STATUS_INVALID_PARAMETER; goto Done; }
  }
  GPIO_CLX_AcquireInterruptLock(D,(BANK_ID)Bank);
  for (I=0;I<Count;I++) {
    N=Bank*32U+Pins[I];
    S=Convert(Connect?MgConnectFunction(&D->Core,N,Function,Pull,Drive):MgDisconnectFunction(&D->Core,N));
    if (!NT_SUCCESS(S)) break;
  }
  if (!NT_SUCCESS(S) && Connect) {
    /* Undo earlier pins and retry a snapshot the failed pin could not restore. */
    for (J=0;J<=I && J<Count;J++) {
      N=Bank*32U+Pins[J];
      if (D->Core.Pin[N].Saved) (void)MgDisconnect(&D->Core,N,0);
    }
  }
  GPIO_CLX_ReleaseInterruptLock(D,(BANK_ID)Bank);
Done:
  MgReleaseConfigurationLock(D); return S;
}
/* VendorData is optional: one byte 0x80|raw drive (0..7). */
NTSTATUS MgConnectFunctionConfig(PVOID Context,PGPIO_CONNECT_FUNCTION_CONFIG_PINS_PARAMETERS P) {
  int Drive=-1;
  if (!P) return STATUS_INVALID_PARAMETER;
  if (P->FunctionNumber<1 || P->FunctionNumber>7 ||
      P->PullConfiguration>GPIO_PIN_PULL_CONFIGURATION_NONE || P->ConnectFlags.AsULONG) return STATUS_NOT_SUPPORTED;
  if (P->VendorDataLength) {
    UCHAR Value;
    if (P->VendorDataLength!=1) return STATUS_NOT_SUPPORTED;
    if (!P->VendorData) return STATUS_INVALID_PARAMETER;
    Value=*(const UCHAR *)P->VendorData;
    if ((Value&0xF8U)!=0x80U) return STATUS_NOT_SUPPORTED;
    Drive=Value&7;
  }
  return FunctionPins(Context,P->BankId,P->PinNumberTable,P->PinCount,1,P->FunctionNumber,
      (MG_PULL)P->PullConfiguration,Drive);
}
NTSTATUS MgDisconnectFunctionConfig(PVOID Context,PGPIO_DISCONNECT_FUNCTION_CONFIG_PINS_PARAMETERS P) {
  if (!P || P->DisconnectFlags.AsULONG) return STATUS_INVALID_PARAMETER;
  return FunctionPins(Context,P->BankId,P->PinNumberTable,P->PinCount,0,0,MgPullDefault,-1);
}
NTSTATUS MgReadPins(PVOID Context,PGPIO_READ_PINS_MASK_PARAMETERS P) {
  MG_DEVICE *D=Context; uint32_t Value; NTSTATUS S;
  if (!D || !P || !P->PinValues || P->Flags.Reserved0) return STATUS_INVALID_PARAMETER;
  if (!EnterDirql(D)) return STATUS_DEVICE_NOT_READY;
  S=Convert(MgRead(&D->Core,P->BankId,P->Flags.WriteConfiguredPins,&Value));
  LeaveDirql(D); if (NT_SUCCESS(S)) *P->PinValues=Value; return S;
}
NTSTATUS MgWritePins(PVOID Context,PGPIO_WRITE_PINS_MASK_PARAMETERS P) {
  MG_DEVICE *D=Context;
  NTSTATUS S;
  uint32_t New=0;
  if (!D || !P || P->BankId>=MG_BANKS || P->Flags.AsULONG ||
      ((P->SetMask|P->ClearMask)>>32) || (P->SetMask&P->ClearMask)) return STATUS_INVALID_PARAMETER;
  if (!EnterDirql(D)) return STATUS_DEVICE_NOT_READY;
  /* Only free physical pins can await connection. MgWrite validates the
   * entire remainder before writing any already connected outputs. */
  unsigned Bank=P->BankId;
  uint32_t Set=(uint32_t)P->SetMask,Clear=(uint32_t)P->ClearMask;
  for (unsigned N=Bank*32U;N<MG_PINS && N<(Bank+1)*32U;N++) {
    uint32_t Bit=1U<<(N%32U);
    if (((Set|Clear)&Bit) && !D->Core.Pin[N].Saved && !D->Core.Pin[N].Kind &&
        !(D->Core.Owned[Bank]&Bit) && !MgConnPinsOwns(&D->Core,N)) New|=Bit;
  }
  S=Convert(MgWrite(&D->Core,Bank,Set&~New,Clear&~New));
  if (NT_SUCCESS(S) && New) {
    for (unsigned I=0;I<32;I++) {
      uint32_t Bit=1U<<I;
      if (New&Bit) InterlockedExchange8(&D->InitialOutput[Bank*32U+I],(Set&Bit)?2:1);
    }
  }
  LeaveDirql(D); return S;
}
NTSTATUS MgDeviceAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
    T70_TRACE_ENTRY();
  WDF_OBJECT_ATTRIBUTES A; WDFDEVICE Device; NTSTATUS S;
  MG_INTERFACE_CONTEXT *Q; MTK_GPS_LNA_INTERFACE Interface={0}; WDF_QUERY_INTERFACE_CONFIG Query;
  MTK_HEADSET_PINS_INTERFACE Headset={0};
  MTK_CONN_PINS_INTERFACE ConnPins={0}; MTK_PMIC_IRQ_GATE_INTERFACE PmicGate={0}; ULONG I;
  S=GPIO_CLX_ProcessAddDevicePreDeviceCreate(Driver,Init,&A); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  for (I=0;I<RTL_NUMBER_OF(MgSurpriseRemovalStates);I++) {
    S=WdfDeviceInitRegisterPnpStateChangeCallback(Init,MgSurpriseRemovalStates[I],
        MgPnpStateChange,StateNotificationEnterState);
    if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  }
  S=WdfDeviceCreate(&Init,&A,&Device); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,MG_INTERFACE_CONTEXT);
  S=WdfObjectAllocateContext(Device,&A,(PVOID *)&Q); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  Q->Device=Device; KeInitializeMutex(&Q->Gate,0); KeInitializeSpinLock(&Q->ReferenceLock);
  ExInitializeRundownProtection(&Q->PmicGateRundown);
  S=GPIO_CLX_ProcessAddDevicePostDeviceCreate(Driver,Device); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  Interface.Header.Size=sizeof(Interface); Interface.Header.Version=MTK_GPS_LNA_INTERFACE_VERSION;
  Interface.Header.Context=Q; Interface.Header.InterfaceReference=MgInterfaceReference;
  Interface.Header.InterfaceDereference=MgInterfaceDereference;
  Interface.Acquire=MgLnaAcquire; Interface.Set=MgLnaSet; Interface.Release=MgLnaRelease;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Query,(PINTERFACE)&Interface,&GUID_MTK_GPS_LNA_INTERFACE_V1,NULL);
  S=WdfDeviceAddQueryInterface(Device,&Query); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  ConnPins.Header.Size=sizeof(ConnPins); ConnPins.Header.Version=MTK_CONN_PINS_INTERFACE_VERSION;
  ConnPins.Header.Context=Q; ConnPins.Header.InterfaceReference=MgInterfaceReference;
  ConnPins.Header.InterfaceDereference=MgInterfaceDereference;
  ConnPins.Acquire=MgConnAcquire; ConnPins.Read=MgConnRead;
  ConnPins.Write=MgConnWrite; ConnPins.Release=MgConnRelease;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Query,(PINTERFACE)&ConnPins,&GUID_MTK_CONN_PINS_INTERFACE_V1,NULL);
  S=WdfDeviceAddQueryInterface(Device,&Query); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  S=WdfDeviceCreateDeviceInterface(Device,&GUID_DEVINTERFACE_MTK_CONN_PINS,NULL);
  if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  Headset.Header=Interface.Header; Headset.Header.Size=sizeof(Headset); Headset.Header.Version=1;
  Headset.Check=MgHeadsetCheck;
  Headset.Begin=MgHeadsetAcquire; Headset.SelectMic=MgHeadsetSelect; Headset.End=MgHeadsetRelease;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Query,(PINTERFACE)&Headset,&GUID_MTK_HEADSET_PINS_V1,NULL);
  S=WdfDeviceAddQueryInterface(Device,&Query); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  S=WdfDeviceCreateDeviceInterface(Device,&GUID_DEVINTERFACE_MTK_HEADSET_PINS,NULL);
  if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  PmicGate.Header=Interface.Header;
  PmicGate.Header.Size=sizeof(PmicGate); PmicGate.Header.Version=1;
  PmicGate.Acquire=MgPmicGateAcquire; PmicGate.Release=MgPmicGateRelease;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Query,(PINTERFACE)&PmicGate,&GUID_MTK_PMIC_IRQ_GATE_INTERFACE_V1,NULL);
  if (NT_SUCCESS(WdfDeviceAddQueryInterface(Device,&Query)))
    (void)WdfDeviceCreateDeviceInterface(Device,&GUID_DEVINTERFACE_MTK_PMIC_IRQ_GATE,NULL);
  /* In DeviceAdd, WDF enables the marker on PnP start and disables it on stop. */
  return (NTSTATUS)T70_TRACE_RESULT(WdfDeviceCreateDeviceInterface(Device,&GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY,NULL));
}
VOID MgDriverUnload(WDFDRIVER Driver) {
    T70_TRACE_ENTRY(); (void)GPIO_CLX_UnregisterClient(Driver);     T70_TRACE_DONE();
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Object,PUNICODE_STRING Path) {
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config; WDFDRIVER Driver; GPIO_CLIENT_REGISTRATION_PACKET R; NTSTATUS S;
  WDF_DRIVER_CONFIG_INIT(&Config,MgDeviceAdd); Config.EvtDriverUnload=MgDriverUnload;
  S=WdfDriverCreate(Object,Path,WDF_NO_OBJECT_ATTRIBUTES,&Config,&Driver); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  RtlZeroMemory(&R,sizeof(R)); R.Version=GPIO_CLIENT_VERSION; R.Size=sizeof(R); R.ControllerContextSize=sizeof(MG_DEVICE);
  R.CLIENT_PrepareController=MgPrepare; R.CLIENT_ReleaseController=MgRelease;
  R.CLIENT_StartController=MgControllerStart; R.CLIENT_StopController=MgControllerStop;
  R.CLIENT_QueryControllerBasicInformation=MgInformation;
  R.CLIENT_EnableInterrupt=MgInterruptEnable; R.CLIENT_DisableInterrupt=MgInterruptDisable;
  R.CLIENT_MaskInterrupts=MgInterruptMask; R.CLIENT_UnmaskInterrupt=MgInterruptUnmask;
  R.CLIENT_QueryActiveInterrupts=MgActiveInterrupts;
  /* MT6789 EINT has one mask and no independent interrupt enable register
   * (mtk-eint.c). GpioClx's optional QueryEnabledInterrupts requires a
   * direct hardware query of enables, distinct from temporary masks. */
  R.CLIENT_ClearActiveInterrupts=MgClearInterrupts; R.CLIENT_ReconfigureInterrupt=MgReconfigure;
  R.CLIENT_ConnectIoPins=MgConnectIo; R.CLIENT_DisconnectIoPins=MgDisconnectIo;
  R.CLIENT_ReadGpioPinsUsingMask=MgReadPins; R.CLIENT_WriteGpioPinsUsingMask=MgWritePins;
  R.CLIENT_ConnectFunctionConfigPins=MgConnectFunctionConfig;
  R.CLIENT_DisconnectFunctionConfigPins=MgDisconnectFunctionConfig;
  return (NTSTATUS)T70_TRACE_RESULT(GPIO_CLX_RegisterClient(Driver,&R,Path));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
