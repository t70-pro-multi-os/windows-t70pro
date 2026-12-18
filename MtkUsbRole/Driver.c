/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RoleBoard.h"
#define T70_TRACE_DRIVER "MtkUsbRole"
#include "../Tools/T70DriverTrace.h"
#include <UrsCx.h>
#include <MtkTypecRolePortInterface.h>
#include "../MtkUsbFunction/Peer.h"
#include "RoleLease.h"
#include "HostPeer.h"

#define ROLE_MAC_POWER 0x01U
#define ROLE_MAC_DEVCTL 0x60U
#define ROLE_MAC_L1_STATUS 0xa0U
#define ROLE_MAC_L1_MASK 0xa4U
#define ROLE_POWER_SOFTCONN 0x40U
#define ROLE_POWER_TRANSIENT 0x0cU
#define ROLE_DEVCTL_SESSION_HOST_REQUEST 0x03U
#define ROLE_L1_PIO 0x07U

static const GUID GUID_DEVINTERFACE_MTK_USB_ROLE_V1 =
  {0xc643b1da,0xc84e,0x432c,{0x96,0x15,0x25,0x3d,0x88,0x3c,0xe0,0x8c}};

/* Offline diagnostic ABI: fixed little-endian DWORDs, never pointers or tokens. */
enum { DiagRoleSet, DiagPark, DiagDrain, DiagD0Exit, DiagRelease, DiagCount };
enum { PhaseReport=1, PhaseBegin, PhasePowerUp, PhaseRecover, PhaseInitialize,
       PhaseNeutral, PhaseRoute, PhaseConfirm, PhaseTransition, PhaseStale,
       PhaseDrain, PhasePowerDown, PhaseRelease };
typedef struct {
  ULONG Version, Bytes, Status, Phase, Requested, Assigned, Reported, Route;
  ULONG GenerationLo, GenerationHi, Flags, Platform, CleanupPlatform, CleanupRoute;
  ULONG TimeLo, TimeHi;
} ROLE_DIAG;
C_ASSERT(sizeof(ROLE_DIAG)==64);

static ROLE_DIAG RoleDiagInit(void)
{
  ROLE_DIAG Record={0};
  Record.Platform=Record.CleanupPlatform=Record.CleanupRoute=MAXULONG;
  return Record;
}

typedef struct {
  ROLE_BOARD Board;
  WDFWAITLOCK Gate;
  WDFSPINLOCK Lock;
  WDFWORKITEM Work;
  WDFTIMER Timer;
  volatile LONG Running, Working, Pending;
  WDFIOTARGET Port;
  MTK_TYPEC_ROLE_PORT_INTERFACE PortApi;
  ULONGLONG Subscription;

  /* The spin lock protects dispatch-level port updates and function leases.
   * The passive gate serializes role programming, targets, and PnP cleanup. */
  MTK_USB_ROLE_LEASE_STATE LeaseState;
  MTK_TYPEC_ROLE_PORT_STATE PortState;
  MTK_MUSB_ROLE_ROUTE Route;
  ULONGLONG Observation;
  URS_ROLE Assigned;
  URS_HARDWARE_EVENT Reported;
  BOOLEAN DetachRequired;
  ULONGLONG RetryAfter;
  MTK_USB_FN_KICK *LeaseKick;
  PVOID LeaseContext;
  volatile LONG64 FunctionToken; /* also read by the child ISR at DIRQL */
  ULONGLONG AttachPermit;

  MTK_MUSB_ROLE_CORE Hardware;
  MTK_MUSB_PLATFORM_IO Registers;
  MTK_TYPEC_ROLE_PORT_STATE ProofPort;
  uint64_t ProgrammingToken;
  MTK_MUSB_ROLE_ROUTE ProgrammingRoute;
  BOOLEAN ClockLive, DataReleased;
  DECLSPEC_ALIGN(8) volatile LONG64 DiagLast[DiagCount][2];
} ROLE_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ROLE_DEVICE, RoleDevice)

typedef struct {
  ROLE_DEVICE *Device;
  BOOLEAN Gone, Attached;
} ROLE_PORT_TARGET;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ROLE_PORT_TARGET, RolePortTarget)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD RoleAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE RolePrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE RoleReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY RoleD0Entry;
static EVT_WDF_DEVICE_D0_EXIT RoleD0Exit;
static EVT_WDF_WORKITEM RoleWorker;
static EVT_WDF_TIMER RoleTimer;
static EVT_URS_DEVICE_FILTER_RESOURCE_REQUIREMENTS RoleFilterResources;
static EVT_URS_SET_ROLE RoleSet;

/* Gate held at snapshot time; leave the controller completely untouched. */
static void RoleDiagSnapshot(ROLE_DEVICE *D, ROLE_DIAG *Record, ULONG Requested, NTSTATUS Status)
{
  ULONGLONG Time=KeQueryInterruptTime();
  Record->Version=1;
  Record->Bytes=sizeof(*Record);
  Record->Status=(ULONG)Status;
  Record->Requested=Requested;
  Record->Assigned=(ULONG)D->Assigned;
  Record->Reported=(ULONG)D->Reported;
  Record->TimeLo=(ULONG)Time;
  Record->TimeHi=(ULONG)(Time>>32);
  WdfSpinLockAcquire(D->Lock);
  Record->Route=(ULONG)D->Route;
  Record->GenerationLo=(ULONG)D->PortState.Generation;
  Record->GenerationHi=(ULONG)(D->PortState.Generation>>32);
  Record->Flags=(D->LeaseState.Lease?1U:0U)|(D->ClockLive?2U:0U)|(D->DataReleased?4U:0U)|
      (D->DetachRequired?8U:0U)|(D->LeaseState.Online?16U:0U)|(D->LeaseState.Faulted?32U:0U);
  WdfSpinLockRelease(D->Lock);
}

/* PASSIVE_LEVEL only, with no controller locks held. Separate failure budget
 * preserves the first failed attempt even immediately after success. */
static void RoleDiagPublish(ROLE_DEVICE *D, ULONG Lane, ROLE_DIAG *Record)
{
  static PCWSTR const Keys[DiagCount][2]={
    {L"RoleSetV1",L"RoleSetFailureV1"},{L"ParkV1",L"ParkFailureV1"},
    {L"DrainV1",L"DrainFailureV1"},{L"D0ExitV1",L"D0ExitFailureV1"},
    {L"ReleaseV1",L"ReleaseFailureV1"}
  };
  ULONG Failure=NT_SUCCESS((NTSTATUS)Record->Status)?0U:1U;
  volatile LONG64 *Last=&D->DiagLast[Lane][Failure];
  LONG64 Now=(LONG64)(((ULONGLONG)Record->TimeHi<<32)|Record->TimeLo)+1;
  LONG64 Prior=InterlockedCompareExchange64(Last,0,0);
  if (Prior&&Now-Prior<10000000LL) return;
  if (InterlockedCompareExchange64(Last,Now,Prior)!=Prior) return;
  (void)RtlCreateRegistryKey(RTL_REGISTRY_SERVICES,L"MtkUsbRole\\Parameters");
  (void)RtlCreateRegistryKey(RTL_REGISTRY_SERVICES,L"MtkUsbRole\\Parameters\\Diag");
  (void)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES,L"MtkUsbRole\\Parameters\\Diag",
      (PWSTR)Keys[Lane][Failure],REG_BINARY,Record,sizeof(*Record));
}

static void RoleSignal(ROLE_DEVICE *D)
{
  InterlockedExchange(&D->Pending,1);
  if (InterlockedCompareExchange(&D->Running,1,1)) WdfWorkItemEnqueue(D->Work);
}

static void RoleObserveLocked(ROLE_DEVICE *D, MTK_USB_ROLE Role)
{
  uint64_t Lease=D->LeaseState.Lease;
  BOOLEAN WasReady=MtkUsbRoleReady(&D->LeaseState,Lease);
  if (!++D->Observation) D->Observation=1;
  MtkUsbRoleObserve(&D->LeaseState,Role,D->Observation);
  D->AttachPermit=0;
  if (WasReady&&!MtkUsbRoleReady(&D->LeaseState,Lease)) {
    D->DetachRequired=TRUE;
    if (D->LeaseKick) D->LeaseKick(D->LeaseContext);
  }
}

static void RolePortStateChanged(ROLE_DEVICE *D, const MTK_TYPEC_ROLE_PORT_STATE *State)
{
  WdfSpinLockAcquire(D->Lock);
  if (D->PortState.Generation!=State->Generation||D->PortState.Role!=State->Role) {
    D->PortState=*State;
    if (D->Route==MtkMusbRoleDirectTypec) {
      D->Route=MtkMusbRoleNoRoute;
      RoleObserveLocked(D,MtkUsbRoleNone);
    }
  }
  WdfSpinLockRelease(D->Lock);
}

static VOID NTAPI RolePortChanged(PVOID Context, const MTK_TYPEC_ROLE_PORT_STATE *State)
{
  ROLE_DEVICE *D=Context;
  RolePortStateChanged(D,State);
  RoleSignal(D);
}

/* Gate held. Do not hold the spin lock across the provider's unsubscribe. */
static void RoleUnbind(ROLE_DEVICE *D)
{
  if (D->Subscription) {
    (void)D->PortApi.Unsubscribe(D->PortApi.Header.Context,D->Subscription);
    D->Subscription=0;
  }
  if (D->PortApi.Header.InterfaceDereference)
    D->PortApi.Header.InterfaceDereference(D->PortApi.Header.Context);
  RtlZeroMemory(&D->PortApi,sizeof(D->PortApi));
  D->Port=NULL;
  MTK_TYPEC_ROLE_PORT_STATE Gone={.Size=sizeof(Gone)};
  RolePortStateChanged(D,&Gone);
}

static void RoleRemovePort(WDFIOTARGET Target)
{
  ROLE_PORT_TARGET *Peer=RolePortTarget(Target);
  ROLE_DEVICE *D=Peer->Device;
  (void)WdfWaitLockAcquire(D->Gate,NULL);
  Peer->Gone=TRUE;
  if (D->Port==Target) RoleUnbind(D);
  WdfWaitLockRelease(D->Gate);
  RoleSignal(D);
}

static NTSTATUS RoleQueryRemove(WDFIOTARGET Target)
{
  RoleRemovePort(Target);
  WdfIoTargetCloseForQueryRemove(Target);
  return STATUS_SUCCESS;
}

static VOID RoleRemoved(WDFIOTARGET Target)
{
  ROLE_PORT_TARGET *Peer=RolePortTarget(Target);
  ROLE_DEVICE *D=Peer->Device;
  RoleRemovePort(Target);
  (void)WdfWaitLockAcquire(D->Gate,NULL);
  BOOLEAN Delete=Peer->Attached;
  Peer->Attached=FALSE;
  WdfWaitLockRelease(D->Gate);
  if (Delete) {
    WdfIoTargetClose(Target);
    WdfObjectDelete(Target);
  }
}

static void RoleDiscoverPort(ROLE_DEVICE *D)
{
  PZZWSTR Names=NULL;
  UNICODE_STRING Name;
  WDF_OBJECT_ATTRIBUTES Attributes;
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDFIOTARGET Target;
  MTK_TYPEC_ROLE_PORT_INTERFACE Api={0};
  MTK_TYPEC_ROLE_PORT_STATE Initial={.Size=sizeof(Initial)};
  NTSTATUS Status;
  BOOLEAN Bound=FALSE;

  (void)WdfWaitLockAcquire(D->Gate,NULL);
  BOOLEAN Present=D->Port!=NULL;
  WdfWaitLockRelease(D->Gate);
  if (Present) return;

  Status=IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_TYPEC_ROLE_PORT,NULL,0,&Names);
  if (!NT_SUCCESS(Status)||!Names) return;
  RtlInitUnicodeString(&Name,Names);
  /* This board contains a single persistent Type-C connector. */
  if (!Name.Length||Names[Name.Length/sizeof(WCHAR)+1]) {
    ExFreePool(Names);
    return;
  }

  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes,ROLE_PORT_TARGET);
  Status=WdfIoTargetCreate(D->Board.Device,&Attributes,&Target);
  if (!NT_SUCCESS(Status)) {
    ExFreePool(Names);
    return;
  }
  ROLE_PORT_TARGET *Peer=RolePortTarget(Target);
  Peer->Device=D;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&Name,FILE_READ_ATTRIBUTES);
  Open.ShareAccess=FILE_SHARE_READ|FILE_SHARE_WRITE;
  Open.EvtIoTargetQueryRemove=RoleQueryRemove;
  Open.EvtIoTargetRemoveCanceled=RoleRemoved;
  Open.EvtIoTargetRemoveComplete=RoleRemoved;
  Status=WdfIoTargetOpen(Target,&Open);
  ExFreePool(Names);
  if (NT_SUCCESS(Status))
    Status=WdfIoTargetQueryForInterface(Target,&GUID_MTK_TYPEC_ROLE_PORT_INTERFACE,
        &Api.Header,sizeof(Api),MTK_TYPEC_ROLE_PORT_VERSION,NULL);
  if (NT_SUCCESS(Status)) {
    (void)WdfWaitLockAcquire(D->Gate,NULL);
    if (!Peer->Gone&&!D->Port&&InterlockedCompareExchange(&D->Running,1,1)&&
        Api.Header.Size==sizeof(Api)&&Api.Header.Version==MTK_TYPEC_ROLE_PORT_VERSION&&
        Api.Header.Context&&Api.Header.InterfaceReference&&Api.Header.InterfaceDereference&&
        Api.Subscribe&&Api.Unsubscribe&&Api.GetState&&Api.ConfirmFunction) {
      if (Api.Subscribe(Api.Header.Context,RolePortChanged,D,&D->Subscription,&Initial)==STATUS_SUCCESS) {
        D->PortApi=Api;
        D->Port=Target;
        Peer->Attached=TRUE;
        Bound=TRUE;
        /* The subscriber can already have received a newer snapshot. */
        WdfSpinLockAcquire(D->Lock);
        if (!D->PortState.Generation) D->PortState=Initial;
        WdfSpinLockRelease(D->Lock);
      }
    }
    WdfWaitLockRelease(D->Gate);
    if (!Bound&&Api.Header.InterfaceDereference) Api.Header.InterfaceDereference(Api.Header.Context);
  }
  if (!Bound) {
    WdfIoTargetClose(Target);
    WdfObjectDelete(Target);
  }
}

static void RoleUpdateRoute(ROLE_DEVICE *D)
{
  MTK_MUSB_ROLE_EVIDENCE Pins={0};
  BOOLEAN HavePins=NT_SUCCESS(RoleBoardReadPins(&D->Board,&Pins));
  MTK_MUSB_ROLE_ROUTE Route=MtkMusbRoleNoRoute;
  MTK_USB_ROLE Role=MtkUsbRoleNone;
  WdfSpinLockAcquire(D->Lock);
  if (HavePins&&D->LeaseState.Online) {
    if (!Pins.Gpio[MtkUsbHubGpioId].PhysicalInput) {
      Role=MtkUsbRoleHost;
      Route=MtkMusbRolePogoHub;
    } else if (D->PortState.Role==MtkTypecRoleHost||D->PortState.Role==MtkTypecRoleFunction) {
      Role=D->PortState.Role==MtkTypecRoleHost?MtkUsbRoleHost:MtkUsbRoleFunction;
      Route=MtkMusbRoleDirectTypec;
    }
  }
  if (D->LeaseState.ObservedRole!=Role||D->Route!=Route) {
    D->Route=Route;
    RoleObserveLocked(D,Role);
  }
  WdfSpinLockRelease(D->Lock);
}

static int RoleProof(void *Context, uint64_t Token, MTK_MUSB_ROLE_EVIDENCE *Evidence)
{
  ROLE_DEVICE *D=Context;
  MTK_TYPEC_ROLE_PORT_STATE Current={.Size=sizeof(Current)};
  BOOLEAN CurrentPlan;
  if (!Token||Token!=D->ProgrammingToken||!D->ClockLive) return 0;
  Evidence->Flags=MtkMusbRoleExclusive|MtkMusbRoleClocksLive|MtkMusbRoleOldStackDrained;
  WdfSpinLockAcquire(D->Lock);
  CurrentPlan=D->LeaseState.ProgrammingObservation!=0&&D->LeaseState.Transition==Token;
  WdfSpinLockRelease(D->Lock);
  if (CurrentPlan&&D->ProgrammingRoute==MtkMusbRolePogoHub)
    Evidence->Flags|=MtkMusbRoleHostAuthorized;
  if (CurrentPlan&&D->ProgrammingRoute==MtkMusbRoleDirectTypec&&D->Port&&
      D->PortApi.GetState(D->PortApi.Header.Context,&Current)==STATUS_SUCCESS&&
      RtlEqualMemory(&Current,&D->ProofPort,sizeof(Current))) {
    if (Current.Role==MtkTypecRoleHost)
      Evidence->Flags|=MtkMusbRoleHostAuthorized;
    if (Current.Role==MtkTypecRoleFunction&&D->DataReleased)
      Evidence->Flags|=MtkMusbRoleUfp|MtkMusbRoleExternalVbus|MtkMusbRoleBoostOff|MtkMusbRoleDataLinesReleased;
  }
  /* Missing GPIO evidence blocks a data route. It must not block removing
   * a pull-up and masking an otherwise accessible idle controller. */
  (void)RoleBoardReadPins(&D->Board,Evidence);
  return 1;
}

/* An earlier failed write can leave the platform core quarantined. Reuse
 * its mapping only after proving that the controller is parked and that
 * the PHY can be powered down. */
static NTSTATUS RoleRecoverHardware(ROLE_DEVICE *D)
{
  MTK_MUSB_PLATFORM_IO *Io=&D->Registers;
  uint8_t Power,Devctl;
  uint32_t Mask;
  if (!Io->Read8(Io->Context,ROLE_MAC_POWER,&Power)||!Io->Read8(Io->Context,ROLE_MAC_DEVCTL,&Devctl)||
      !Io->Read32(Io->Context,ROLE_MAC_L1_MASK,&Mask)||Mask||
      (Power&(ROLE_POWER_SOFTCONN|ROLE_POWER_TRANSIENT))||(Devctl&ROLE_DEVCTL_SESSION_HOST_REQUEST)||
      MtkMusbPlatformCheckQuiescent(Io,1)!=MtkMusbPlatformSuccess)
    return STATUS_DEVICE_NOT_READY;
  NTSTATUS Status=RoleBoardRoute(&D->Board,MtkMusbRoleNoRoute);
  if (NT_SUCCESS(Status)) Status=RoleBoardPowerDown(&D->Board);
  if (!NT_SUCCESS(Status)) return Status;
  RtlZeroMemory(&D->Hardware,sizeof(D->Hardware));
  Status=RoleBoardPowerUp(&D->Board);
  D->ClockLive=NT_SUCCESS(Status);
  return Status;
}

/* Passive gate held. A transition cannot start until all prior child MMIO
 * and its interrupt have drained. The core checks that the engines agree. */
static NTSTATUS RoleProgram(ROLE_DEVICE *D, MTK_USB_ROLE Role, ROLE_DIAG *Diag)
{
  uint64_t Token;
  NTSTATUS Status;
  MTK_MUSB_PLATFORM_STATUS Result;
  if (Diag) Diag->Phase=PhaseBegin;
  WdfSpinLockAcquire(D->Lock);
  Token=MtkUsbRoleBegin(&D->LeaseState,Role);
  D->ProgrammingRoute=D->Route;
  D->ProofPort=D->PortState;
  WdfSpinLockRelease(D->Lock);
  if (!Token) return STATUS_DEVICE_BUSY;

  D->ProgrammingToken=Token;
  D->DataReleased=FALSE;
  if (Diag) Diag->Phase=PhasePowerUp;
  Status=RoleBoardPowerUp(&D->Board);
  D->ClockLive=NT_SUCCESS(Status);
  if (!D->ClockLive) goto Done;
  if (D->Hardware.Role==MtkMusbRoleFaulted) {
    if (Diag) Diag->Phase=PhaseRecover;
    Status=RoleRecoverHardware(D);
    if (!NT_SUCCESS(Status)) goto Done;
  }
  if (!D->Hardware.Io.Phy) {
    MTK_MUSB_ROLE_IO Io={D->Registers,MTK_MUSB_PLATFORM_CONTROLLER_BASE,&D->Board.PhyCore,
      D->Board.HostTuning,D,RoleProof,RoleBoardDelay};
    Result=MtkMusbRoleInitialize(&D->Hardware,&Io);
    if (Diag) { Diag->Phase=PhaseInitialize; Diag->Platform=(ULONG)Result; }
    if (Result!=MtkMusbPlatformSuccess) {
      Status=STATUS_DEVICE_CONFIGURATION_ERROR;
      goto Done;
    }
  }

  Result=MtkMusbRoleTransition(&D->Hardware,Token,MtkMusbRoleNeutral,MtkMusbRoleNoRoute);
  if (Diag) { Diag->Phase=PhaseNeutral; Diag->Platform=(ULONG)Result; }
  if (Result!=MtkMusbPlatformSuccess) {
    Status=STATUS_IO_DEVICE_ERROR;
    goto Done;
  }
  if (Diag) Diag->Phase=PhaseRoute;
  Status=RoleBoardRoute(&D->Board,Role==MtkUsbRoleNone?MtkMusbRoleNoRoute:D->ProgrammingRoute);
  if (!NT_SUCCESS(Status)||Role==MtkUsbRoleNone) goto Done;

  if (Role==MtkUsbRoleFunction) {
    if (Diag) Diag->Phase=PhaseConfirm;
    Status=D->Port?D->PortApi.ConfirmFunction(D->PortApi.Header.Context,&D->ProofPort):STATUS_DEVICE_NOT_READY;
    if (!NT_SUCCESS(Status)) goto Done;
    D->DataReleased=TRUE;
  }
  Result=MtkMusbRoleTransition(&D->Hardware,Token,
      Role==MtkUsbRoleHost?MtkMusbRoleHost:MtkMusbRoleDevice,D->ProgrammingRoute);
  if (Diag) { Diag->Phase=PhaseTransition; Diag->Platform=(ULONG)Result; }
  if (Result!=MtkMusbPlatformSuccess)
    Status=Result==MtkMusbPlatformNotReady?STATUS_DEVICE_NOT_READY:STATUS_IO_DEVICE_ERROR;
Done:
  WdfSpinLockAcquire(D->Lock);
  BOOLEAN Current=MtkUsbRoleComplete(&D->LeaseState,Token,NT_SUCCESS(Status));
  WdfSpinLockRelease(D->Lock);
  if (!Current&&D->ClockLive) {
    /* Both stacks are out. Isolate a stale route before another attempt. */
    if (D->Hardware.Role!=MtkMusbRoleFaulted&&D->Hardware.Io.Phy) {
      MTK_MUSB_PLATFORM_STATUS Cleanup=MtkMusbRoleTransition(
          &D->Hardware,Token,MtkMusbRoleNeutral,MtkMusbRoleNoRoute);
      if (Diag) Diag->CleanupPlatform=(ULONG)Cleanup;
    }
    NTSTATUS CleanupRoute=RoleBoardRoute(&D->Board,MtkMusbRoleNoRoute);
    if (Diag) Diag->CleanupRoute=(ULONG)CleanupRoute;
    D->DataReleased=FALSE;
  }
  D->ProgrammingToken=0;
  if (Diag&&NT_SUCCESS(Status)&&!Current) Diag->Phase=PhaseStale;
  return NT_SUCCESS(Status)&&!Current?STATUS_DEVICE_NOT_READY:Status;
}

static NTSTATUS RoleSet(WDFDEVICE Device, URS_ROLE Requested)
{
  ROLE_DEVICE *D=RoleDevice(Device);
  MTK_USB_ROLE Role;
  if (Requested==UrsRoleNone) Role=MtkUsbRoleNone;
  else if (Requested==UrsRoleHost) Role=MtkUsbRoleHost;
  else if (Requested==UrsRoleFunction) Role=MtkUsbRoleFunction;
  else return STATUS_INVALID_PARAMETER;

  (void)WdfWaitLockAcquire(D->Gate,NULL);
  BOOLEAN Reported=Role==MtkUsbRoleNone||
      D->Reported==(Role==MtkUsbRoleHost?UrsHardwareEventPortTypeDfp:UrsHardwareEventPortTypeUfp);
  ROLE_DIAG Record=RoleDiagInit();
  Record.Phase=PhaseReport;
  NTSTATUS Status=Reported?RoleProgram(D,Role,&Record):STATUS_DEVICE_NOT_READY;
  if (NT_SUCCESS(Status)) {
    D->Assigned=Requested;
    D->RetryAfter=0;
  } else if (Reported&&Role!=MtkUsbRoleNone) {
    D->RetryAfter=KeQueryInterruptTime()+10000000ULL;
    WdfSpinLockAcquire(D->Lock);
    D->DetachRequired=TRUE;
    WdfSpinLockRelease(D->Lock);
  }
  RoleDiagSnapshot(D,&Record,(ULONG)Role,Status);
  WdfWaitLockRelease(D->Gate);
  RoleSignal(D);
  RoleDiagPublish(D,DiagRoleSet,&Record);
  return Status;
}

static VOID RoleWorker(WDFWORKITEM Work)
{
  ROLE_DEVICE *D=RoleDevice(WdfWorkItemGetParentObject(Work));
  if (InterlockedCompareExchange(&D->Working,1,0)) return;
  InterlockedExchange(&D->Pending,0);
  if (InterlockedCompareExchange(&D->Running,1,1)) {
    RoleDiscoverPort(D);
    (void)WdfWaitLockAcquire(D->Gate,NULL);
    RoleUpdateRoute(D);
    MTK_USB_ROLE Reported=D->Reported==UrsHardwareEventPortTypeUfp?MtkUsbRoleFunction:
        D->Reported==UrsHardwareEventPortTypeDfp?MtkUsbRoleHost:MtkUsbRoleNone;
    WdfSpinLockAcquire(D->Lock);
    MTK_USB_ROLE_ACTION Action=MtkUsbRoleNextAction(&D->LeaseState,Reported,
        D->Reported==UrsHardwareEventDetach,D->DetachRequired,
        D->Assigned!=UrsRoleNone||D->Hardware.Role==MtkMusbRoleFaulted||
        (D->Reported==UrsHardwareEventDetach&&D->Hardware.Role==MtkMusbRoleUnknown));
    BOOLEAN Draining=D->LeaseState.Lease!=0&&
        (D->Reported==UrsHardwareEventDetach||D->DetachRequired);
    WdfSpinLockRelease(D->Lock);
    ROLE_DIAG Record=RoleDiagInit();
    ULONG Lane=DiagCount;
    NTSTATUS Status=STATUS_SUCCESS;
    URS_HARDWARE_EVENT Event=UrsHardwareEventNone;

    /* URS marks the old PDO missing without waiting for its D0Exit. Report
     * detach alone, wait for the lease to drain, and park the controller
     * here. URS does not call the role-programming callback on detach. */
    switch (Action) {
    case MtkUsbRoleReportDetach:
      Event=UrsHardwareEventDetach;
      break;
    case MtkUsbRoleParkController:
      Lane=DiagPark;
      Status=RoleProgram(D,MtkUsbRoleNone,&Record);
      if (NT_SUCCESS(Status)) {
        D->Assigned=UrsRoleNone;
        WdfSpinLockAcquire(D->Lock);
        D->DetachRequired=FALSE;
        WdfSpinLockRelease(D->Lock);
        RoleSignal(D);
      }
      break;
    case MtkUsbRoleReportHost:
    case MtkUsbRoleReportFunction:
      if (KeQueryInterruptTime()>=D->RetryAfter)
        Event=Action==MtkUsbRoleReportHost?UrsHardwareEventPortTypeDfp:UrsHardwareEventPortTypeUfp;
      break;
    case MtkUsbRoleWait:
      if (Draining) { Lane=DiagDrain; Record.Phase=PhaseDrain; Status=STATUS_DEVICE_BUSY; }
      break;
    }
    if (Event!=UrsHardwareEventNone) D->Reported=Event;
    if (Lane!=DiagCount) RoleDiagSnapshot(D,&Record,MtkUsbRoleNone,Status);
    WdfWaitLockRelease(D->Gate);
    if (Event!=UrsHardwareEventNone) UrsReportHardwareEvent(D->Board.Device,Event);
    if (Lane!=DiagCount) RoleDiagPublish(D,Lane,&Record);
  }
  InterlockedExchange(&D->Working,0);
  if (InterlockedCompareExchange(&D->Pending,0,0)) RoleSignal(D);
}

static VOID RoleTimer(WDFTIMER Timer)
{
  RoleSignal(RoleDevice(WdfTimerGetParentObject(Timer)));
}

static bool RoleFnRead8(void *Context, uint32_t Offset, uint8_t *Value)
{
  ROLE_DEVICE *D=Context;
  return (BOOLEAN)(Offset<0x100&&D->Registers.Read8(D->Registers.Context,Offset,Value));
}

static bool RoleFnRead16(void *Context, uint32_t Offset, uint16_t *Value)
{
  ROLE_DEVICE *D=Context;
  return (BOOLEAN)(Offset<0x100&&D->Registers.Read16(D->Registers.Context,Offset,Value));
}

static bool RoleFnWrite8(void *Context, uint32_t Offset, uint8_t Value)
{
  ROLE_DEVICE *D=Context;
  if (Offset>=0x100) return false;
  if (Offset!=ROLE_MAC_POWER||!(Value&ROLE_POWER_SOFTCONN))
    return D->Registers.Write8(D->Registers.Context,Offset,Value)!=0;

  /* The confirmation can race a Type-C callback on another processor.
   * Commit the pull-up under the same lock used to revoke the lease. */
  WdfSpinLockAcquire(D->Lock);
  ULONGLONG Token=(ULONGLONG)InterlockedCompareExchange64(&D->FunctionToken,0,0);
  bool Written=false;
  if (Token&&D->AttachPermit==Token&&MtkUsbRoleReady(&D->LeaseState,Token)) {
    D->AttachPermit=0;
    Written=D->Registers.Write8(D->Registers.Context,Offset,Value)!=0;
  }
  WdfSpinLockRelease(D->Lock);
  return Written;
}

static bool RoleFnWrite16(void *Context, uint32_t Offset, uint16_t Value)
{
  ROLE_DEVICE *D=Context;
  return (BOOLEAN)(Offset<0x100&&D->Registers.Write16(D->Registers.Context,Offset,Value));
}

/* Gate held. Revalidate the role after a child-only suspend. A successful
 * D0 exit ended the previous lease, even if URS kept the same child. */
static NTSTATUS RolePrepareGrant(ROLE_DEVICE *D, MTK_USB_ROLE Role, URS_ROLE Assigned,
                                 uint64_t *Observation, MTK_TYPEC_ROLE_PORT_STATE *Port) {
  WdfSpinLockAcquire(D->Lock);
  BOOLEAN Valid=D->LeaseState.Online&&D->Assigned==Assigned&&
      D->LeaseState.ObservedRole==Role&&!D->LeaseState.Lease&&!D->DetachRequired;
  BOOLEAN Reprogram=Valid&&D->LeaseState.ProgrammedObservation==0;
  if (Port) *Port=D->PortState;
  *Observation=D->LeaseState.Observation;
  WdfSpinLockRelease(D->Lock);
  if (!Valid) return STATUS_DEVICE_NOT_READY;
  return Reprogram?RoleProgram(D,Role,NULL):STATUS_SUCCESS;
}

static NTSTATUS NTAPI RoleAcquireFunction(PVOID Context, MTK_USB_FN_KICK *Kick, PVOID KickContext,
                                          MTK_USB_FN_LEASE *Lease)
{
  ROLE_DEVICE *D=Context;
  MTK_TYPEC_ROLE_PORT_STATE Port;
  uint64_t Observation;
  if (!Kick||!Lease||KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(Lease,sizeof(*Lease));
  (void)WdfWaitLockAcquire(D->Gate,NULL);
  NTSTATUS Status=D->Port?RolePrepareGrant(D,MtkUsbRoleFunction,UrsRoleFunction,&Observation,&Port):
      STATUS_DEVICE_NOT_READY;
  if (NT_SUCCESS(Status)) Status=D->PortApi.ConfirmFunction(D->PortApi.Header.Context,&Port);
  if (NT_SUCCESS(Status)) {
    WdfSpinLockAcquire(D->Lock);
    Lease->Token=MtkUsbRoleAcquire(&D->LeaseState,MtkUsbRoleFunction,Observation);
    if (Lease->Token) {
      D->LeaseKick=Kick;
      D->LeaseContext=KickContext;
      InterlockedExchange64(&D->FunctionToken,(LONG64)Lease->Token);
      Lease->Io=(MTK_MUSB_FUNCTION_IO){D,RoleFnRead8,RoleFnRead16,RoleFnWrite8,RoleFnWrite16};
    }
    WdfSpinLockRelease(D->Lock);
    if (!Lease->Token) Status=STATUS_DEVICE_NOT_READY;
  }
  WdfWaitLockRelease(D->Gate);
  return Status;
}

static ULONG NTAPI RoleFunctionReady(PVOID Context, ULONGLONG Token)
{
  ROLE_DEVICE *D=Context;
  WdfSpinLockAcquire(D->Lock);
  BOOLEAN Ready=MtkUsbRoleReady(&D->LeaseState,Token);
  WdfSpinLockRelease(D->Lock);
  return Ready?MtkUsbFnReady:0;
}

static NTSTATUS NTAPI RoleConfirmAttach(PVOID Context,ULONGLONG Token)
{
  ROLE_DEVICE *D=Context;
  MTK_TYPEC_ROLE_PORT_STATE Port;
  MTK_MUSB_ROLE_EVIDENCE Pins={0};
  NTSTATUS Status=STATUS_DEVICE_NOT_READY;
  if (!Token||KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  (void)WdfWaitLockAcquire(D->Gate,NULL);
  WdfSpinLockAcquire(D->Lock);
  BOOLEAN Ready=D->Port&&D->LeaseState.ProgrammedRole==MtkUsbRoleFunction&&
      MtkUsbRoleReady(&D->LeaseState,Token);
  Port=D->PortState;
  WdfSpinLockRelease(D->Lock);
  if (Ready&&NT_SUCCESS(RoleBoardReadPins(&D->Board,&Pins))&&
      MtkMusbRoleVerifyRoute(&Pins,MtkMusbRoleDirectTypec)==MtkMusbPlatformSuccess) {
    Status=D->PortApi.ConfirmFunction(D->PortApi.Header.Context,&Port);
    if (NT_SUCCESS(Status)&&(!NT_SUCCESS(RoleBoardReadPins(&D->Board,&Pins))||
        MtkMusbRoleVerifyRoute(&Pins,MtkMusbRoleDirectTypec)!=MtkMusbPlatformSuccess||
        !RoleFunctionReady(D,Token))) Status=STATUS_DEVICE_NOT_READY;
  }
  WdfSpinLockAcquire(D->Lock);
  if (NT_SUCCESS(Status)) {
    if (D->LeaseState.ProgrammedRole==MtkUsbRoleFunction&&MtkUsbRoleReady(&D->LeaseState,Token))
      D->AttachPermit=Token;
    else Status=STATUS_DEVICE_NOT_READY;
  }
  if (!NT_SUCCESS(Status)&&D->LeaseState.Lease==Token&&D->LeaseState.ProgrammedRole==MtkUsbRoleFunction)
    RoleObserveLocked(D,MtkUsbRoleNone);
  WdfSpinLockRelease(D->Lock);
  WdfWaitLockRelease(D->Gate);
  if (!NT_SUCCESS(Status)) RoleSignal(D);
  return Status;
}

static BOOLEAN NTAPI RoleFunctionReadL1(PVOID Context,ULONGLONG Token,ULONG Offset,PULONG Value)
{
  ROLE_DEVICE *D=Context;
  if (!Token||(Offset!=ROLE_MAC_L1_STATUS&&Offset!=ROLE_MAC_L1_MASK)||
      (ULONGLONG)InterlockedCompareExchange64(&D->FunctionToken,0,0)!=Token) return FALSE;
  uint32_t Read;
  if (!Value||!D->Registers.Read32(D->Registers.Context,Offset,&Read)) return FALSE;
  *Value=Read;
  return TRUE;
}

static BOOLEAN NTAPI RoleFunctionWriteL1(PVOID Context,ULONGLONG Token,ULONG Offset,ULONG Value)
{
  ROLE_DEVICE *D=Context;
  return Token&&Offset==ROLE_MAC_L1_MASK&&!(Value&~ROLE_L1_PIO)&&
         (ULONGLONG)InterlockedCompareExchange64(&D->FunctionToken,0,0)==Token&&
         D->Registers.Write32(D->Registers.Context,Offset,Value);
}

static VOID NTAPI RoleReleaseLease(PVOID Context, ULONGLONG Token, BOOLEAN Clean)
{
  ROLE_DEVICE *D=Context;
  WdfSpinLockAcquire(D->Lock);
  if (MtkUsbRoleRelease(&D->LeaseState,Token,Clean!=FALSE)) {
    InterlockedExchange64(&D->FunctionToken,0);
    D->AttachPermit=0;
    D->LeaseKick=NULL;
    D->LeaseContext=NULL;
  }
  WdfSpinLockRelease(D->Lock);
  RoleSignal(D);
}

static void RoleFillHostLease(ROLE_DEVICE *D,ULONGLONG Token,MTK_USB_ROLE_HOST_LEASE *Lease)
{
  Lease->Token=Token;
  if (D->Route==MtkMusbRolePogoHub) {
    Lease->PowerPath=MTK_MUSB_PLATFORM_POWER_PATH_ID_LOW_HUB;
    Lease->TypecSample=0;
  } else {
    Lease->PowerPath=MTK_MUSB_PLATFORM_POWER_PATH_TYPEC_ONLY;
    Lease->TypecSample=D->PortState.HostPowerSample;
  }
}

static NTSTATUS NTAPI RoleAcquireHost(PVOID Context,MTK_USB_ROLE_HOST_KICK *Kick,PVOID KickContext,
                                      MTK_USB_ROLE_HOST_LEASE *Lease)
{
  ROLE_DEVICE *D=Context;
  uint64_t Observation;
  if (!Kick||!Lease||KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(Lease,sizeof(*Lease));
  (void)WdfWaitLockAcquire(D->Gate,NULL);
  NTSTATUS Status=RolePrepareGrant(D,MtkUsbRoleHost,UrsRoleHost,&Observation,NULL);
  if (NT_SUCCESS(Status)) {
    WdfSpinLockAcquire(D->Lock);
    uint64_t Token=MtkUsbRoleAcquire(&D->LeaseState,MtkUsbRoleHost,Observation);
    if (Token) {
      D->LeaseKick=Kick;
      D->LeaseContext=KickContext;
      RoleFillHostLease(D,Token,Lease);
    } else Status=STATUS_DEVICE_NOT_READY;
    WdfSpinLockRelease(D->Lock);
  }
  WdfWaitLockRelease(D->Gate);
  return Status;
}

static NTSTATUS NTAPI RoleReadHost(PVOID Context,ULONGLONG Token,MTK_USB_ROLE_HOST_LEASE *Lease)
{
  ROLE_DEVICE *D=Context;
  if (!Lease) return STATUS_INVALID_PARAMETER;
  WdfSpinLockAcquire(D->Lock);
  BOOLEAN Ready=D->LeaseState.ProgrammedRole==MtkUsbRoleHost&&MtkUsbRoleReady(&D->LeaseState,Token);
  if (Ready) RoleFillHostLease(D,Token,Lease);
  WdfSpinLockRelease(D->Lock);
  return Ready?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}

static VOID RoleReference(PVOID Context)
{
  WdfObjectReference(((ROLE_DEVICE *)Context)->Board.Device);
}

static VOID RoleDereference(PVOID Context)
{
  WdfObjectDereference(((ROLE_DEVICE *)Context)->Board.Device);
}

static NTSTATUS RoleExpose(ROLE_DEVICE *D)
{
  MTK_USB_FN_PEER Peer={0};
  WDF_QUERY_INTERFACE_CONFIG Config;
  Peer.Header.Size=sizeof(Peer);
  Peer.Header.Version=MTK_USB_FUNCTION_PEER_VERSION;
  Peer.Header.Context=D;
  Peer.Header.InterfaceReference=RoleReference;
  Peer.Header.InterfaceDereference=RoleDereference;
  Peer.Acquire=RoleAcquireFunction;
  Peer.Ready=RoleFunctionReady;
  Peer.Release=RoleReleaseLease;
  Peer.ReadL1=RoleFunctionReadL1;
  Peer.WriteL1=RoleFunctionWriteL1;
  Peer.ConfirmAttach=RoleConfirmAttach;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Config,&Peer.Header,&GUID_MTK_USB_FUNCTION_PEER_V1,NULL);
  NTSTATUS Status=WdfDeviceAddQueryInterface(D->Board.Device,&Config);
  if (!NT_SUCCESS(Status)) return Status;

  MTK_USB_ROLE_HOST_PEER Host={0};
  Host.Header=Peer.Header;
  Host.Header.Size=sizeof(Host);
  Host.Header.Version=MTK_USB_ROLE_HOST_PEER_VERSION;
  Host.Acquire=RoleAcquireHost;
  Host.Read=RoleReadHost;
  Host.Release=RoleReleaseLease;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Config,&Host.Header,&GUID_MTK_USB_ROLE_HOST_PEER,NULL);
  Status=WdfDeviceAddQueryInterface(D->Board.Device,&Config);
  if (!NT_SUCCESS(Status)) return Status;
  return WdfDeviceCreateDeviceInterface(D->Board.Device,&GUID_DEVINTERFACE_MTK_USB_ROLE_V1,NULL);
}

static NTSTATUS RoleFilterResources(WDFDEVICE Device, WDFIORESREQLIST Requirements,
                                    URSIORESLIST Host, URSIORESLIST Function)
{
  UNREFERENCED_PARAMETER(Device);
  WDFIORESLIST List=WdfIoResourceRequirementsListGetIoResList(Requirements,0);
  if (!List) return STATUS_DEVICE_CONFIGURATION_ERROR;
  PIO_RESOURCE_DESCRIPTOR Mac=NULL, Phy=NULL;
  for (ULONG I=0;I<WdfIoResourceListGetCount(List);++I) {
    PIO_RESOURCE_DESCRIPTOR Desc=WdfIoResourceListGetDescriptor(List,I);
    if (!Desc||Desc->Type!=CmResourceTypeMemory) continue;
    const USHORT Access=CM_RESOURCE_MEMORY_READ_ONLY|CM_RESOURCE_MEMORY_WRITE_ONLY;
    if (Desc->Flags&Access) continue;
    if (!Mac&&Desc->u.Memory.MinimumAddress.QuadPart==MTK_MUSB_PLATFORM_CONTROLLER_BASE&&
        Desc->u.Memory.Length==MTK_MUSB_PLATFORM_CONTROLLER_BYTES) Mac=Desc;
    if (!Phy&&Desc->u.Memory.MinimumAddress.QuadPart==MTK_MUSB_PLATFORM_PHY_BASE&&
        Desc->u.Memory.Length==MTK_MUSB_PLATFORM_PHY_REG_BYTES) Phy=Desc;
  }
  if (!Mac||!Phy) return STATUS_DEVICE_CONFIGURATION_ERROR;
  NTSTATUS Status=UrsIoResourceListAppendDescriptor(Host,Mac);
  if (NT_SUCCESS(Status)) Status=UrsIoResourceListAppendDescriptor(Host,Phy);
  if (NT_SUCCESS(Status)) Status=UrsIoResourceListAppendDescriptor(Function,Mac);
  if (NT_SUCCESS(Status)) Status=UrsIoResourceListAppendDescriptor(Function,Phy);
  return Status;
}

static NTSTATUS RolePrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
  ROLE_DEVICE *D=RoleDevice(Device);
  NTSTATUS Status=RoleBoardPrepare(&D->Board,Raw,Translated);
  if (NT_SUCCESS(Status)) D->Registers=RoleBoardControllerIo(&D->Board);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS RoleD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
  ROLE_DEVICE *D=RoleDevice(Device);
  UNREFERENCED_PARAMETER(Previous);
  WdfSpinLockAcquire(D->Lock);
  MtkUsbRoleSetOnline(&D->LeaseState,true);
  WdfSpinLockRelease(D->Lock);
  InterlockedExchange(&D->Running,1);
  WdfTimerStart(D->Timer,WDF_REL_TIMEOUT_IN_MS(250));
  RoleSignal(D);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS RoleD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
  ROLE_DEVICE *D=RoleDevice(Device);
  UNREFERENCED_PARAMETER(Target);
  InterlockedExchange(&D->Running,0);
  WdfTimerStop(D->Timer,TRUE);
  WdfWorkItemFlush(D->Work);
  (void)WdfWaitLockAcquire(D->Gate,NULL);
  WdfSpinLockAcquire(D->Lock);
  RoleObserveLocked(D,MtkUsbRoleNone);
  MtkUsbRoleSetOnline(&D->LeaseState,false);
  BOOLEAN Held=D->LeaseState.Lease!=0;
  WdfSpinLockRelease(D->Lock);
  NTSTATUS Status=Held?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
  ROLE_DIAG Record=RoleDiagInit();
  Record.Phase=PhaseDrain;
  if (!Held&&D->ClockLive) {
    Status=RoleProgram(D,MtkUsbRoleNone,&Record);
    if (NT_SUCCESS(Status)) {
      Record.Phase=PhasePowerDown;
      Status=RoleBoardPowerDown(&D->Board);
    }
    if (NT_SUCCESS(Status)) {
      D->ClockLive=FALSE;
      RtlZeroMemory(&D->Hardware,sizeof(D->Hardware));
    }
  }
  D->Reported=UrsHardwareEventNone;
  if (!Held&&NT_SUCCESS(Status)) {
    WdfSpinLockAcquire(D->Lock);
    D->DetachRequired=FALSE;
    WdfSpinLockRelease(D->Lock);
  }
  RoleDiagSnapshot(D,&Record,MtkUsbRoleNone,Status);
  WdfWaitLockRelease(D->Gate);
  RoleDiagPublish(D,DiagD0Exit,&Record);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS RoleReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
  ROLE_DEVICE *D=RoleDevice(Device);
  UNREFERENCED_PARAMETER(Translated);
  (void)WdfWaitLockAcquire(D->Gate,NULL);
  WdfSpinLockAcquire(D->Lock);
  BOOLEAN Held=D->LeaseState.Lease!=0;
  WdfSpinLockRelease(D->Lock);
  WDFIOTARGET Target=D->Port;
  if (Target) {
    RolePortTarget(Target)->Attached=FALSE;
    RoleUnbind(D);
  }
  if (!Held) RoleBoardRelease(&D->Board);
  NTSTATUS Status=Held?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
  ROLE_DIAG Record=RoleDiagInit();
  Record.Phase=Held?PhaseDrain:PhaseRelease;
  RoleDiagSnapshot(D,&Record,MtkUsbRoleNone,Status);
  WdfWaitLockRelease(D->Gate);
  if (Target) {
    WdfIoTargetClose(Target);
    WdfObjectDelete(Target);
  }
  RoleDiagPublish(D,DiagRelease,&Record);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS RoleAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
  UNREFERENCED_PARAMETER(Driver);
  NTSTATUS Status=UrsDeviceInitInitialize(Init);
  if (!NT_SUCCESS(Status)) return Status;
  WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
  Pnp.EvtDevicePrepareHardware=RolePrepare;
  Pnp.EvtDeviceReleaseHardware=RoleReleaseHardware;
  Pnp.EvtDeviceD0Entry=RoleD0Entry;
  Pnp.EvtDeviceD0Exit=RoleD0Exit;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init,&Pnp);

  WDFDEVICE Device;
  WDF_OBJECT_ATTRIBUTES Attributes;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes,ROLE_DEVICE);
  Attributes.SynchronizationScope=WdfSynchronizationScopeNone;
  Status=WdfDeviceCreate(&Init,&Attributes,&Device);
  if (!NT_SUCCESS(Status)) return Status;

  ROLE_DEVICE *D=RoleDevice(Device);
  D->Board.Device=Device;
  WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
  Attributes.ParentObject=Device;
  Status=WdfWaitLockCreate(&Attributes,&D->Gate);
  if (NT_SUCCESS(Status)) Status=WdfSpinLockCreate(&Attributes,&D->Lock);
  if (!NT_SUCCESS(Status)) return Status;
  WDF_WORKITEM_CONFIG Work;
  WDF_WORKITEM_CONFIG_INIT(&Work,RoleWorker);
  Work.AutomaticSerialization=FALSE;
  Status=WdfWorkItemCreate(&Work,&Attributes,&D->Work);
  if (!NT_SUCCESS(Status)) return Status;
  WDF_TIMER_CONFIG Timer;
  WDF_TIMER_CONFIG_INIT_PERIODIC(&Timer,RoleTimer,250);
  Timer.AutomaticSerialization=FALSE;
  Status=WdfTimerCreate(&Timer,&Attributes,&D->Timer);
  if (!NT_SUCCESS(Status)) return Status;

  URS_CONFIG Config;
  URS_CONFIG_INIT(&Config,UrsHostInterfaceTypeOther,RoleFilterResources);
  Config.EvtUrsSetRole=RoleSet;
  Status=UrsDeviceInitialize(Device,&Config);
  if (!NT_SUCCESS(Status)) return Status;
  UrsSetHardwareEventSupport(Device,TRUE);
  return RoleExpose(D);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config;
  WDF_DRIVER_CONFIG_INIT(&Config,RoleAdd);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver,RegistryPath,WDF_NO_OBJECT_ATTRIBUTES,&Config,WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
