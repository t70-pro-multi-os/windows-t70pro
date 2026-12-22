// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * MT6789 GNSS location driver (UMDF 2).
 *
 * The stock MNL engine (libmnl.so, staged next to this DLL) runs in this
 * driver's WUDFHost process through MnlHost.h. The INF asks for a host
 * process of its own (UmdfHostProcessSharing=ProcessSharingDisabled):
 *   - the engine shares the process with no other driver;
 *   - an engine whose threads do not stop (MNL_E_POISONED) is dropped by
 *     failing the device, and the restart runs in a new process.
 * The UMDF host is started without a dynamic-code mitigation. A policy
 * added outside the image (exploit protection, IFEO) still blocks the
 * loader; the provider records the process's dynamic-code policy before it
 * creates the engine (GN_DIAG_DYNAMIC_CODE_PROHIBITED), so such a failure
 * shows as MNL_E_EXEC with that flag. Every engine call goes through
 * MnlHost*, so an out-of-process engine only needs another implementation
 * of that header.
 *
 * Locks, in acquisition order:
 *   EngineLock  wait lock, always acquired with a bound; serializes MnlHost*
 *               calls, the lower channel lifecycle and the diagnostic record.
 *   Gate        wait lock; DDI state. Holders never block on I/O.
 *   FixLock     spin lock; the NMEA assembler fed by engine threads.
 *
 * The engine runs while a session needs it and for GN_ENGINE_LINGER_MS
 * after, so back-to-back single-shot sessions keep the receiver warm.
 */
#define WIN32_NO_STATUS
#include <windows.h>
#define T70_TRACE_DRIVER "MtkGnss"
#define T70_TRACE_UMDF
#include "../Tools/T70DriverTrace.h"
#undef T70_TRACE_UMDF
#undef WIN32_NO_STATUS
#include <winioctl.h>
#include <wdf.h>
#include <initguid.h>
#include <gnssdriver.h>
#include "Nmea.h"
#include "Lower.h"
#include "MnlHost.h"
#include "Diag.h"

EVT_WDF_DRIVER_DEVICE_ADD GnDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY GnD0Entry;
EVT_WDF_DEVICE_D0_EXIT GnD0Exit;
EVT_WDF_DEVICE_RELEASE_HARDWARE GnReleaseHardware;
EVT_WDF_DEVICE_SURPRISE_REMOVAL GnRemoved;
EVT_WDF_DEVICE_FILE_CREATE GnFileCreate;
EVT_WDF_FILE_CLEANUP GnFileCleanup;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL GnIoctl;
EVT_WDF_TIMER GnPoll;
EVT_WDF_WORKITEM GnWork;
EVT_WDF_OBJECT_CONTEXT_CLEANUP GnDeviceCleanup;

#define GN_POLL_MS 200U
#define GN_LOWER_POLL_MS 1000U
#define GN_FIX_MAX_AGE_MS 5000U
#define GN_MAX_PENDING_FIX_REQUESTS 8U
#define GN_MAX_PENDING_LISTENERS 4U
/* Keep the receiver warm for the adapter's repeated single-shot requests. */
#define GN_ENGINE_LINGER_MS 5000U
/* Stock mnld's timer_start (0xa0840), timer_stop (0x59280) and
 * timer_nmea_monitor (0xa0844). */
#define GN_ENGINE_START_MS 35000U
#define GN_ENGINE_STOP_MS 30000U
#define GN_ENGINE_SILENCE_MS 10000U
/* Longest EngineLock holder: a recovery's stop, then a start that destroys
 * the old engine first and stops again when it fails, with margin. */
#define GN_ENGINE_LOCK_MS (GN_ENGINE_START_MS+3U*GN_ENGINE_STOP_MS+5000U)
#define GN_WORK_ROUNDS 4U
#define GN_IMAGE_MAX (64U<<20)
#define GN_PATH 512U
#define GN_PATH_UTF8 (3U*GN_PATH)
#define GN_INJECT_MAX_AGE_S 3600U
#define GN_AGNSS_TIME 1U
#define GN_AGNSS_POSITION 2U
#define GN_NAN UINT64_C(0x7ff8000000000000)
#define GN_FILETIME_1970 UINT64_C(116444736000000000)

typedef struct {
  WDFDEVICE Device;
  WDFWAITLOCK Gate, EngineLock;
  WDFSPINLOCK FixLock;
  WDFQUEUE Waiters, Listeners;
  WDFTIMER Timer;
  WDFWORKITEM Work;
  WDFFILEOBJECT Owner;
  WDFKEY Key;
  GN_LOWER Lower;
  /* Gate */
  BOOLEAN Ready, Enabled, PlatformKnown, AgnssPlatform, Active, Faulted, HaveEvent, FinalSeen;
  BOOLEAN DrainPending, ListenDrainPending, EngineUp, WaitLower, HaveFix, L5Active;
  NTSTATUS DrainStatus, ListenDrainStatus, SessionStatus, FaultStatus;
  ULONG AgnssWant, Sessions, Fixes, FinalFixes, AgnssRequests;
  ULONGLONG Lease, LastClock, EventClock, StartClock, IdleSince, LowerPollClock;
  GNSS_FIXSESSION_PARAM Session;
  GNSS_EVENT_2 Event;
  GN_FIX Fix;
  GN_FIX Take;
  /* EngineLock */
  MNL_HOST *Host;
  BOOLEAN Running, Poisoned, HostL5, L5Disabled, ColdNext, NoGpsRecorded, WaitRecorded, EnableL5, L5Running;
  ULONG EngineState, StartType, Starts, StartFailures, Stops, Recoveries;
  ULONG InjectTime, InjectPosition, DeleteAiding, PoisonCount, Mitigation;
  PVOID Image;
  SIZE_T ImageSize;
  CHAR DataDirectory[GN_PATH_UTF8], ConfigDirectory[GN_PATH_UTF8];
  GN_DIAG Diag;
  /* FixLock */
  GN_NMEA Nmea;
  BOOLEAN Trouble, Asserted, ConnAssert, EngineRestart, Silent;
  ULONG LastEvent, LastEventDetail;
  ULONGLONG EpochClock;
} GN_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GN_DEVICE, GnContext)

/* Circular-normal radius scale: r(p) = sigma * GnScale[p], p in percent.
 * A 68 % radius becomes p % by GnScale[p] / GnScale[68]. */
static const double GnScale[100]={
  0,0.1417768376957354,0.20101098137922449,0.24681656137588731,0.28573412298938033,
  0.32029141227185776,0.35178232962469141,0.38097425853943334,0.4083665239439957,0.43430560546979197,
  0.45904360502642072,0.48277078672171436,0.50563498990850086,0.52775385803138886,0.54922288687669174,
  0.57012091611828264,0.59051399161201557,0.61045815285159966,0.63000149003607631,0.64918569194900244,
  0.66804723083657747,0.68661828335847541,0.70492745626553599,0.7230003653310384,0.74086010245087475,
  0.75852761644093214,0.77602202647079754,0.7933608823728332,0.8105603826637916,0.82763555862079297,
  0.84460043090059156,0.86146814379967884,0.87825108119715378,0.89496096741380338,0.91160895559627531,
  0.92820570574895112,0.94476145415487767,0.96128607562635449,0.97778913978730586,0.99427996239970573,
  1.0107676525947897,1.0272611567487322,1.0437692996459245,1.0603008234963709,1.0768644253135509,
  1.0934687931126525,1.1101226413543839,1.126834746035078,1.1436139798084526,1.1604693475174306,
  1.1774100225154747,1.1944453841657765,1.2115850569235331,1.2288389514318243,1.2462173080959809,
  1.2637307436457907,1.2813903012508174,1.299207504823251,1.3171944182274102,1.3353637102181439,
  1.353728726055671,1.372303566896512,1.3911031782450254,1.4101434489752218,1.4294413227075684,
  1.4490149236627468,1.4688836995296326,1.489068584398725,1.5095921854516636,1.5304789978976809,
  1.5517556536555206,1.5734512105569827,1.5955974904799064,1.6182294769183772,1.6413857852233333,
  1.6651092223153954,1.6894474573896319,1.7144538314337552,1.7401883418927824,1.7667188504482927,
  1.7941225779941015,1.8224879735250112,1.8519170759469368,1.882528534674508,1.9144615241619822,
  1.9478808920906232,1.9829840424838687,2.0200103111254433,2.0592540087129083,2.101083012729255,
  2.1459660262893472,2.1945138908887647,2.2475447244974931,2.3061916819435364,2.3720922059481735,
  2.4477468306808161,2.5372724823590387,2.6482288033023056,2.7971496225365367,3.0348542587702925};
/* 0 or out of range means the DDI default of 95 %. */
static double GnFrom68(double Radius68,ULONG Percent) {
  if (!Percent || Percent>99U) Percent=95U;
  return Radius68*GnScale[Percent]/GnScale[68];
}

static VOID GnBits(double *P,uint64_t V) { RtlCopyMemory(P,&V,sizeof(V)); }
static uint64_t GnRaw(double V) { uint64_t B; RtlCopyMemory(&B,&V,sizeof(B)); return B; }
static BOOLEAN GnFinite(double V) { return (GnRaw(V)&UINT64_C(0x7ff0000000000000))!=UINT64_C(0x7ff0000000000000); }
static BOOLEAN GnTimestamp(int64_t Ms,ULONGLONG *Stamp) {
  ULONGLONG Magnitude;
  if (Ms<0) {
    Magnitude=0U-(ULONGLONG)Ms;
    if (Magnitude>GN_FILETIME_1970/10000U) return FALSE;
    *Stamp=GN_FILETIME_1970-Magnitude*10000U;
  } else {
    if ((ULONGLONG)Ms>(UINT64_MAX-GN_FILETIME_1970)/10000U) return FALSE;
    *Stamp=GN_FILETIME_1970+(ULONGLONG)Ms*10000U;
  }
  return TRUE;
}
static NTSTATUS GnMnlStatus(int R) {
  switch (R) {
    case MNL_OK: return STATUS_SUCCESS;
    case MNL_E_INVALID: return STATUS_INVALID_DEVICE_STATE;
    case MNL_E_IMAGE: return STATUS_INVALID_IMAGE_FORMAT;
    case MNL_E_MEMORY: return STATUS_INSUFFICIENT_RESOURCES;
    case MNL_E_EXEC: return STATUS_DYNAMIC_CODE_BLOCKED;
    case MNL_E_SYMBOL: return STATUS_ENTRYPOINT_NOT_FOUND;
    case MNL_E_TIMEOUT: return STATUS_IO_TIMEOUT;
    case MNL_E_LOWER: return STATUS_IO_DEVICE_ERROR;
    case MNL_E_RESET: return STATUS_CONNECTION_RESET;
    case MNL_E_POISONED: return STATUS_INTERNAL_ERROR;
    default: return STATUS_UNSUCCESSFUL;
  }
}
/* Results after which another start cannot work until ResetEngine. */
static BOOLEAN GnPermanent(int R) {
  return R==MNL_E_IMAGE || R==MNL_E_EXEC || R==MNL_E_SYMBOL || R==MNL_E_MEMORY || R==MNL_E_INVALID || R==MNL_E_POISONED;
}
static BOOLEAN GnEngineAcquire(GN_DEVICE *D) {
  LONGLONG Timeout=WDF_REL_TIMEOUT_IN_MS(GN_ENGINE_LOCK_MS);
  return WdfWaitLockAcquire(D->EngineLock,&Timeout)==STATUS_SUCCESS;
}

/* ---- Diagnostic record (EngineLock held) ---- */
static const WCHAR GnNameAttempt[]=L"Attempt",GnNameStage[]=L"Stage",GnNameStatus[]=L"Status",
  GnNameDetail[]=L"Detail",GnNameDiag[]=L"Diag",GnNamePoison[]=L"PoisonCount",GnNameEnableL5[]=L"EnableL5";
static VOID GnName(UNICODE_STRING *N,PCWSTR Name,USHORT Bytes) {
  N->Buffer=(PWSTR)Name; N->Length=(USHORT)(Bytes-sizeof(WCHAR)); N->MaximumLength=Bytes;
}
static BOOLEAN GnKey(GN_DEVICE *D) {
  if (D->Key) return TRUE;
  if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(D->Device,PLUGPLAY_REGKEY_DEVICE|WDF_REGKEY_DEVICE_SUBKEY,
      KEY_READ|KEY_SET_VALUE,WDF_NO_OBJECT_ATTRIBUTES,&D->Key))) D->Key=NULL;
  return D->Key!=NULL;
}
static VOID GnSetULong(GN_DEVICE *D,PCWSTR Name,USHORT Bytes,ULONG Value) {
  UNICODE_STRING N;
  if (!GnKey(D)) return;
  GnName(&N,Name,Bytes);
  (void)WdfRegistryAssignULong(D->Key,&N,Value);
}
#define GN_SET(D,Name,Value) GnSetULong(D,Name,(USHORT)sizeof(Name),(ULONG)(Value))
static ULONG GnGetULong(GN_DEVICE *D,PCWSTR Name,USHORT Bytes) {
  UNICODE_STRING N; ULONG Value=0;
  if (!GnKey(D)) return 0;
  GnName(&N,Name,Bytes);
  if (!NT_SUCCESS(WdfRegistryQueryULong(D->Key,&N,&Value))) Value=0;
  return Value;
}
static VOID GnFlush(GN_DEVICE *D) {
  if (D->Key) (void)RegFlushKey((HKEY)WdfRegistryWdmGetHandle(D->Key));
}
static VOID GnAttempt(GN_DEVICE *D,ULONG Stage) {
  GN_SET(D,GnNameAttempt,GN_ATTEMPT_MARK|Stage);
  GnFlush(D);
}
static VOID GnFill(GN_DEVICE *D) {
  GN_DIAG *R=&D->Diag; GN_LOWER_VIEW V;
  R->Magic=GN_DIAG_MAGIC; R->Version=GN_DIAG_VERSION; R->Size=sizeof(*R); R->Sequence++;
  R->EngineState=D->EngineState; R->StartType=D->StartType; R->PoisonCount=D->PoisonCount;
  R->Starts=D->Starts; R->StartFailures=D->StartFailures; R->Stops=D->Stops; R->Recoveries=D->Recoveries;
  R->InjectTime=D->InjectTime; R->InjectPosition=D->InjectPosition; R->DeleteAiding=D->DeleteAiding;
  R->ImageBytes=(ULONG)D->ImageSize;
  R->Flags=D->Mitigation|(D->HostL5?GN_DIAG_HOST_L5:0U)|(D->L5Disabled?GN_DIAG_L5_DISABLED:0U)|
    (D->ColdNext?GN_DIAG_COLD_NEXT:0U)|(D->Image?GN_DIAG_IMAGE:0U)|(D->EnableL5?GN_DIAG_L5_ENABLED:0U)|
    (D->L5Running?GN_DIAG_L5_RUNNING:0U);
  GnLowerView(&D->Lower,&V);
  R->LowerState=V.State; R->Functions=V.Functions; R->ResetPhase=V.ResetPhase; R->MaxWrite=V.MaxWrite;
  R->MaxRead=V.MaxRead; R->LowerFlags=V.Flags; R->LowerLastEvent=V.LastEvent;
  R->Session[0]=V.Session[0]; R->Session[1]=V.Session[1]; R->Generation=V.Generation; R->EventSequence=V.EventSequence;
  WdfSpinLockAcquire(D->Lower.Lock);
  R->ChipId=D->Lower.Info.ChipId; R->AdieId=D->Lower.Info.AdieId;
  R->IcHwVersion=D->Lower.Info.IcHwVersion; R->IcFwVersion=D->Lower.Info.IcFwVersion;
  RtlCopyMemory(&R->Lower,&D->Lower.Stats,sizeof(R->Lower));
  WdfSpinLockRelease(D->Lower.Lock);
  RtlZeroMemory(&R->Host,sizeof(R->Host));
  if (D->Host) MnlHostGetDiag(D->Host,&R->Host);
  R->Host.Size=sizeof(R->Host);
  WdfWaitLockAcquire(D->Gate,NULL);
  R->Flags|=(D->Faulted?GN_DIAG_FAULTED:0U)|(D->Enabled?GN_DIAG_ENABLED:0U)|(D->Active?GN_DIAG_SESSION:0U)|
    (D->FinalSeen?GN_DIAG_FINAL:0U)|(D->AgnssPlatform?GN_DIAG_AGNSS_PLATFORM:0U)|(D->Ready?GN_DIAG_READY:0U);
  R->Sessions=D->Sessions; R->Fixes=D->Fixes; R->FinalFixes=D->FinalFixes; R->AgnssRequests=D->AgnssRequests;
  R->SessionStatus=(uint32_t)D->SessionStatus;
  WdfWaitLockRelease(D->Gate);
  WdfSpinLockAcquire(D->FixLock);
  R->LastEvent=D->LastEvent; R->LastEventDetail=D->LastEventDetail;
  R->NmeaSentences=D->Nmea.Sentences; R->NmeaAccepted=D->Nmea.Accepted; R->NmeaChecksum=D->Nmea.Checksum;
  R->NmeaMalformed=D->Nmea.Malformed; R->NmeaIgnored=D->Nmea.Ignored; R->NmeaEpochs=D->Nmea.Epochs;
  R->NmeaNoFix=D->Nmea.NoFix; R->NmeaNoDate=D->Nmea.NoDate; R->NmeaGsvDropped=D->Nmea.GsvDropped;
  WdfSpinLockRelease(D->FixLock);
}
static VOID GnRecord(GN_DEVICE *D,ULONG Stage,NTSTATUS Status,LONG Detail) {
  UNICODE_STRING N;
  D->Diag.Stage=Stage; D->Diag.Status=(uint32_t)Status; D->Diag.Detail=Detail;
  GnFill(D);
  if (!GnKey(D)) return;
  GnName(&N,GnNameDiag,sizeof(GnNameDiag));
  (void)WdfRegistryAssignValue(D->Key,&N,REG_BINARY,sizeof(D->Diag),&D->Diag);
  GN_SET(D,GnNameStage,Stage); GN_SET(D,GnNameStatus,Status); GN_SET(D,GnNameDetail,Detail);
  GN_SET(D,GnNameAttempt,Stage);
  GnFlush(D);
}

/* ---- Request queues (complete outside Gate) ---- */
static VOID GnQueueDrain(GN_DEVICE *D,NTSTATUS Status) { D->DrainStatus=Status; D->DrainPending=TRUE; }
static VOID GnListenDrain(GN_DEVICE *D,NTSTATUS Status) { D->ListenDrainStatus=Status; D->ListenDrainPending=TRUE; }
static VOID GnDrainQueue(GN_DEVICE *D,WDFQUEUE Queue,BOOLEAN *Pending,NTSTATUS *Status) {
  for (;;) {
    WDFREQUEST Requests[GN_MAX_PENDING_FIX_REQUESTS]; ULONG Count=0,I; NTSTATUS S;
    WdfWaitLockAcquire(D->Gate,NULL);
    if (!*Pending) { WdfWaitLockRelease(D->Gate); return; }
    S=*Status;
    while (Count<RTL_NUMBER_OF(Requests) && NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Queue,&Requests[Count]))) Count++;
    if (Count<RTL_NUMBER_OF(Requests)) *Pending=FALSE;
    WdfWaitLockRelease(D->Gate);
    for (I=0;I<Count;I++) WdfRequestComplete(Requests[I],S);
    if (Count<RTL_NUMBER_OF(Requests)) return;
  }
}
static VOID GnDrainPending(GN_DEVICE *D) {
  GnDrainQueue(D,D->Waiters,&D->DrainPending,&D->DrainStatus);
  GnDrainQueue(D,D->Listeners,&D->ListenDrainPending,&D->ListenDrainStatus);
}

/* ---- Session state (Gate held) ---- */
static VOID GnDiscardEvent(GN_DEVICE *D) {
  D->HaveEvent=FALSE; D->EventClock=0; RtlSecureZeroMemory(&D->Event,sizeof(D->Event));
}
static VOID GnClear(GN_DEVICE *D) {
  GnDiscardEvent(D); D->FinalSeen=FALSE; D->HaveFix=FALSE; D->SessionStatus=STATUS_SUCCESS;
  RtlSecureZeroMemory(&D->Fix,sizeof(D->Fix));
}
/* A session that needs a fix, or an engine that ran for a session ended
 * less than GN_ENGINE_LINGER_MS ago. A failed start does not linger. */
static BOOLEAN GnWantEngine(const GN_DEVICE *D,ULONGLONG Now) {
  if (!D->Ready || !D->Enabled || D->Faulted) return FALSE;
  if (D->Active && !D->FinalSeen) return TRUE;
  return D->EngineUp && D->IdleSince && Now>=D->IdleSince && Now-D->IdleSince<GN_ENGINE_LINGER_MS;
}
/* The session ends with Status; its pending and later GETs get Status. */
static VOID GnSessionFail(GN_DEVICE *D,NTSTATUS Status) {
  if (!D->Active || D->FinalSeen) return;
  GnDiscardEvent(D); D->FinalSeen=TRUE; D->SessionStatus=Status; D->IdleSince=GetTickCount64();
  GnQueueDrain(D,Status);
}
static VOID GnFault(GN_DEVICE *D,NTSTATUS Status) {
  D->Faulted=TRUE; D->FaultStatus=Status; GnSessionFail(D,Status);
}
static VOID GnEndSession(GN_DEVICE *D,NTSTATUS Pending) {
  if (D->Active) D->IdleSince=GetTickCount64();
  D->Active=FALSE; GnClear(D); GnQueueDrain(D,Pending);
}
static BOOLEAN GnCachedFresh(const GN_DEVICE *D,ULONGLONG Now) {
  return Now>=D->EventClock && Now-D->EventClock<=GN_FIX_MAX_AGE_MS;
}
static NTSTATUS GnDeliver(GN_DEVICE *D,WDFREQUEST R,ULONG_PTR *Bytes) {
  PVOID Out; NTSTATUS S;
  if (!D->HaveEvent) return STATUS_NO_MORE_ENTRIES;
  if (!GnCachedFresh(D,GetTickCount64())) {
    GnDiscardEvent(D);
    return D->FinalSeen?STATUS_IO_TIMEOUT:STATUS_NO_MORE_ENTRIES;
  }
  S=WdfRequestRetrieveOutputBuffer(R,sizeof(D->Event),&Out,NULL);
  if (!NT_SUCCESS(S)) return S;
  RtlCopyMemory(Out,&D->Event,sizeof(D->Event)); *Bytes=sizeof(D->Event);
  GnDiscardEvent(D);
  return STATUS_SUCCESS;
}
static GNSS_FIXDATA_2 *GnInitFixEvent(GNSS_EVENT_2 *Event, ULONG SessionId, BOOLEAN Final)
{
  RtlZeroMemory(Event, sizeof(*Event));
  Event->Size = sizeof(*Event);
  Event->Version = GNSS_DRIVER_VERSION_6;
  Event->EventType = GNSS_Event_FixAvailable_2;
  Event->EventDataSize = sizeof(Event->FixData2);
  GNSS_FIXDATA_2 *Fix = &Event->FixData2;
  Fix->Size = sizeof(*Fix);
  Fix->Version = GNSS_DRIVER_VERSION_6;
  Fix->FixSessionID = SessionId;
  Fix->IsFinalFix = Final;
  return Fix;
}

/* GNSS_FIXDATA_ACCURACY_2.HorizontalAccuracy is a 95 % radius by
 * definition; its confidence fields are reserved and stay 0. */
static VOID GnMapFix(const GN_FIX *X,const GNSS_FIXSESSION_PARAM *P,BOOLEAN Final,GNSS_EVENT_2 *E) {
  GNSS_FIXDATA_2 *F=GnInitFixEvent(E,P->FixSessionID,Final);
  GNSS_FIXDATA_ACCURACY_2 *A=&F->AccuracyData; ULONGLONG Stamp=0; ULONG I;
  (void)GnTimestamp(X->UtcMs,&Stamp);
  F->FixTimeStamp.dwLowDateTime=(DWORD)Stamp; F->FixTimeStamp.dwHighDateTime=(DWORD)(Stamp>>32);
  F->FixStatus=STATUS_SUCCESS; F->FixLevelOfDetails=GNSS_FIXDETAIL_BASIC;
  F->BasicData.Size=sizeof(F->BasicData); F->BasicData.Version=GNSS_DRIVER_VERSION_6;
  F->BasicData.Latitude=X->Latitude; F->BasicData.Longitude=X->Longitude;
  if (X->Flags&GN_FIX_MSL) F->BasicData.Altitude=X->AltitudeMsl; else GnBits(&F->BasicData.Altitude,GN_NAN);
  if (X->Flags&GN_FIX_ELLIPSOID) F->BasicData.AltitudeEllipsoid=X->AltitudeEllipsoid; else GnBits(&F->BasicData.AltitudeEllipsoid,GN_NAN);
  if (X->Flags&GN_FIX_SPEED) F->BasicData.Speed=X->Speed; else GnBits(&F->BasicData.Speed,GN_NAN);
  if (X->Flags&GN_FIX_HEADING) F->BasicData.Heading=X->Heading; else GnBits(&F->BasicData.Heading,GN_NAN);
  A->Size=sizeof(*A); A->Version=GNSS_DRIVER_VERSION_6;
  GnBits(&A->HorizontalAccuracy,GN_NAN); GnBits(&A->HorizontalErrorMajorAxis,GN_NAN);
  GnBits(&A->HorizontalErrorMinorAxis,GN_NAN); GnBits(&A->HorizontalErrorAngle,GN_NAN);
  GnBits(&A->HeadingAccuracy,GN_NAN); GnBits(&A->AltitudeAccuracy,GN_NAN); GnBits(&A->SpeedAccuracy,GN_NAN);
  GnBits(&A->PositionDilutionOfPrecision,GN_NAN); GnBits(&A->HorizontalDilutionOfPrecision,GN_NAN);
  GnBits(&A->VerticalDilutionOfPrecision,GN_NAN); GnBits(&A->GeometricDilutionOfPrecision,GN_NAN);
  GnBits(&A->TimeDilutionOfPrecision,GN_NAN);
  if ((P->FixLevelOfDetails&GNSS_FIXDETAIL_ACCURACY) && (X->Flags&(GN_FIX_ACCURACY68|GN_FIX_HDOP|GN_FIX_PDOP|GN_FIX_VDOP))) {
    F->FixLevelOfDetails|=GNSS_FIXDETAIL_ACCURACY;
    if (X->Flags&GN_FIX_ACCURACY68) A->HorizontalAccuracy=GnFrom68(X->Accuracy68,95U);
    if (X->Flags&GN_FIX_PDOP) A->PositionDilutionOfPrecision=X->Pdop;
    if (X->Flags&GN_FIX_HDOP) A->HorizontalDilutionOfPrecision=X->Hdop;
    if (X->Flags&GN_FIX_VDOP) A->VerticalDilutionOfPrecision=X->Vdop;
  }
  F->SatelliteData.Size=sizeof(F->SatelliteData); F->SatelliteData.Version=GNSS_DRIVER_VERSION_6;
  if ((P->FixLevelOfDetails&GNSS_FIXDETAIL_SATELLITE) && (X->Flags&GN_FIX_SATELLITES)) {
    F->FixLevelOfDetails|=GNSS_FIXDETAIL_SATELLITE;
    for (I=0;I<X->SatelliteCount && I<GNSS_MAXSATELLITE;I++) {
      const GN_SATELLITE *S=&X->Satellites[I]; GNSS_SATELLITEINFO *O=&F->SatelliteData.SatelliteArray[I];
      O->SatelliteId=((ULONG)S->Constellation<<16)|S->Svid;
      O->UsedInPositiong=(S->Flags&GN_SAT_USED)!=0;
      O->Elevation=(S->Flags&GN_SAT_ELEVATION)?S->Elevation:0.0;
      O->Azimuth=(S->Flags&GN_SAT_AZIMUTH)?S->Azimuth:0.0;
      O->SignalToNoiseRatio=(S->Flags&GN_SAT_CN0)?S->Cn0:0.0;
    }
    F->SatelliteData.SatelliteCount=I;
  }
}
static BOOLEAN GnDeadline(const GN_DEVICE *D,ULONGLONG Now) {
  ULONGLONG Limit=(ULONGLONG)D->Session.SingleShotParam.ResponseTime*1000U;
  return Limit && Now>=D->StartClock && Now-D->StartClock>=Limit;
}
/* Final when no accuracy was asked for, when the 68 % radius scaled to the
 * requested confidence meets the request, or at the advisory response time. */
static BOOLEAN GnFinalFix(const GN_DEVICE *D,const GN_FIX *X,ULONGLONG Now) {
  if (!D->Session.HorizontalAccuracy) return TRUE;
  if ((X->Flags&GN_FIX_ACCURACY68) && GnFrom68(X->Accuracy68,D->Session.HorizontalConfidence)<=(double)D->Session.HorizontalAccuracy) return TRUE;
  return GnDeadline(D,Now);
}
static VOID GnPublish(GN_DEVICE *D,BOOLEAN Final) {
  GnMapFix(&D->Fix,&D->Session,Final,&D->Event);
  D->HaveEvent=TRUE; D->EventClock=D->Fix.ArrivalMs; D->FinalSeen=Final;
  if (Final) D->FinalFixes++;
}

static VOID GnPublishTimeout(GN_DEVICE *D, ULONGLONG Now)
{
  GNSS_FIXDATA_2 *Fix = GnInitFixEvent(&D->Event, D->Session.FixSessionID, TRUE);
  Fix->FixStatus = STATUS_IO_TIMEOUT;
  D->HaveEvent = TRUE;
  D->EventClock = Now;
  D->FinalSeen = TRUE;
}

/* ---- AGNSS requests (Gate held) ---- */
static BOOLEAN GnAgnssFill(GN_DEVICE *D,WDFREQUEST R,ULONG_PTR *Bytes) {
  GNSS_EVENT_2 *E; PVOID Out; size_t Length; ULONG Size; GNSS_AGNSS_REQUEST_TYPE Type;
  if (D->AgnssWant&GN_AGNSS_TIME) Type=GNSS_AGNSS_TimeInjection;
  else if (D->AgnssWant&GN_AGNSS_POSITION) Type=GNSS_AGNSS_PositionInjection;
  else return FALSE;
  if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(R,sizeof(GNSS_EVENT),&Out,&Length))) return FALSE;
  Size=Length>=sizeof(GNSS_EVENT_2)?(ULONG)sizeof(GNSS_EVENT_2):(ULONG)sizeof(GNSS_EVENT);
  E=Out; RtlZeroMemory(E,Size);
  E->Size=Size; E->Version=GNSS_DRIVER_VERSION_6; E->EventType=GNSS_Event_RequireAgnss;
  E->EventDataSize=sizeof(E->AgnssRequest);
  E->AgnssRequest.Size=sizeof(E->AgnssRequest); E->AgnssRequest.Version=GNSS_DRIVER_VERSION_6;
  E->AgnssRequest.RequestType=Type; E->AgnssRequest.BlobFormat=0;
  D->AgnssWant&=Type==GNSS_AGNSS_TimeInjection?~GN_AGNSS_TIME:~GN_AGNSS_POSITION;
  D->AgnssRequests++; *Bytes=Size;
  return TRUE;
}
/* Hands waiting requests to parked listeners; caller completes them. */
static ULONG GnAgnssServe(GN_DEVICE *D,WDFREQUEST *Done,ULONG_PTR *Bytes,ULONG Max) {
  ULONG Count=0;
  while (Count<Max && D->AgnssWant) {
    WDFREQUEST R;
    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(D->Listeners,&R))) break;
    if (!GnAgnssFill(D,R,&Bytes[Count])) Bytes[Count]=0;
    Done[Count++]=R;
  }
  return Count;
}
static VOID GnCompleteListeners(WDFREQUEST *Done,ULONG_PTR *Bytes,ULONG Count) {
  ULONG I;
  for (I=0;I<Count;I++) WdfRequestCompleteWithInformation(Done[I],Bytes[I]?STATUS_SUCCESS:STATUS_BUFFER_TOO_SMALL,Bytes[I]);
}

/* ---- Engine output callbacks (engine threads) ---- */
static void GnOutNmea(void *Context,const char *Sentence,uint32_t Length) {
  GN_DEVICE *D=Context;
  WdfSpinLockAcquire(D->FixLock);
  (void)GnNmeaSentence(&D->Nmea,Sentence,Length,GetTickCount64());
  WdfSpinLockRelease(D->FixLock);
}
/* Runs on engine threads, also while this driver is inside MnlHostStart or
 * MnlHostStop under EngineLock: takes only FixLock. */
static void GnOutEvent(void *Context,uint32_t Code,uint32_t Detail) {
  GN_DEVICE *D=Context; BOOLEAN Kick=FALSE;
  WdfSpinLockAcquire(D->FixLock);
  if (Code==MNL_EVENT_EPOCH) D->EpochClock=GetTickCount64();
  else { D->LastEvent=Code; D->LastEventDetail=Detail; }
  if (Code==MNL_EVENT_RESET_NEEDED) {
    D->Trouble=TRUE; Kick=TRUE;
    if ((Detail&~0xFFu)==MNL_RESET_ASSERT) D->ConnAssert=TRUE;
    else if (Detail==MNL_RESET_ENGINE) D->EngineRestart=TRUE;
  }
  if (Code==MNL_EVENT_ASSERT) { D->Trouble=TRUE; D->Asserted=TRUE; Kick=TRUE; }
  WdfSpinLockRelease(D->FixLock);
  if (Kick) WdfWorkItemEnqueue(D->Work);
}
static VOID GnLowerChanged(PVOID Context) { WdfWorkItemEnqueue(((GN_DEVICE *)Context)->Work); }

/* ---- Engine lifecycle (EngineLock held) ---- */
static VOID GnSetUp(GN_DEVICE *D,BOOLEAN Up) {
  WDFREQUEST Done[2]; ULONG_PTR Bytes[2]; ULONG Count=0;
  if (!Up) D->L5Running=FALSE;
  WdfWaitLockAcquire(D->Gate,NULL);
  D->EngineUp=Up; D->L5Active=Up && D->L5Running;
  if (Up && D->AgnssPlatform) { D->AgnssWant=GN_AGNSS_TIME|GN_AGNSS_POSITION; Count=GnAgnssServe(D,Done,Bytes,2); }
  if (!Up) D->AgnssWant=0;
  if (Up) WdfTimerStart(D->Timer,WDF_REL_TIMEOUT_IN_MS(GN_POLL_MS));
  WdfWaitLockRelease(D->Gate);
  GnCompleteListeners(Done,Bytes,Count);
}
/* The engine cannot be used again in this process: its threads did not
 * stop (the mapping stays), or libmnl aborted. Fail the device so that it
 * restarts in a new host process, as init restarts stock mnld. The framework
 * bounds the restarts (MSDN "Reporting Device Failures"). */
static VOID GnPoison(GN_DEVICE *D) {
  D->Poisoned=TRUE; D->Running=FALSE; D->L5Running=FALSE;
  D->EngineState=D->Host?GN_ENGINE_POISONED:GN_ENGINE_FAILED;
  GnLowerAbortReads(&D->Lower,TRUE);
  GnLowerCloseAll(&D->Lower);
  D->PoisonCount++;
  GN_SET(D,GnNamePoison,D->PoisonCount); GnFlush(D);
  WdfWaitLockAcquire(D->Gate,NULL);
  D->EngineUp=FALSE; GnFault(D,STATUS_INTERNAL_ERROR);
  WdfWaitLockRelease(D->Gate);
  WdfDeviceSetFailed(D->Device,WdfDeviceFailedAttemptRestart);
}
static VOID GnMitigation(GN_DEVICE *D) {
  PROCESS_MITIGATION_DYNAMIC_CODE_POLICY P;
  RtlZeroMemory(&P,sizeof(P));
  if (!GetProcessMitigationPolicy(GetCurrentProcess(),ProcessDynamicCodePolicy,&P,sizeof(P))) D->Mitigation=GN_DIAG_MITIGATION_UNKNOWN;
  else D->Mitigation=P.ProhibitDynamicCode?GN_DIAG_DYNAMIC_CODE_PROHIBITED:0U;
}
static int GnEngineCreate(GN_DEVICE *D,BOOLEAN L5) {
  MNL_HOST_CONFIG C; MNL_HOST_LOWER L; MNL_HOST_OUTPUT O; int R;
  RtlZeroMemory(&C,sizeof(C)); RtlZeroMemory(&O,sizeof(O));
  C.Size=sizeof(C); C.Flags=L5?MNL_HOST_ENABLE_L5:0U;
  C.DataDirectory=D->DataDirectory; C.ConfigDirectory=D->ConfigDirectory;
  C.StartTimeoutMs=GN_ENGINE_START_MS; C.StopTimeoutMs=GN_ENGINE_STOP_MS;
  GnLowerFill(&D->Lower,&L);
  O.Context=D; O.Nmea=GnOutNmea; O.Event=GnOutEvent; O.Log=NULL;
  GnMitigation(D);
  GnAttempt(D,GN_STAGE_ENGINE_CREATE);
  D->Host=NULL;
  R=MnlHostCreate(D->Image,D->ImageSize,&C,&L,&O,&D->Host);
  if (R!=MNL_OK) { D->Host=NULL; D->EngineState=GN_ENGINE_FAILED; }
  else { D->HostL5=L5; D->EngineState=GN_ENGINE_IDLE; }
#ifdef GN_ENGINE_ABSENT
  GnRecord(D,GN_STAGE_ENGINE_CREATE,GnMnlStatus(R),R==MNL_OK?R:GN_DETAIL_ENGINE_ABSENT);
#else
  GnRecord(D,GN_STAGE_ENGINE_CREATE,GnMnlStatus(R),R);
#endif
  return R;
}
static VOID GnAfterStop(GN_DEVICE *D,int R) {
  D->Running=FALSE;
  if (R==MNL_E_POISONED || R==MNL_E_TIMEOUT) { GnPoison(D); return; }
  GnLowerCloseAll(&D->Lower);
  if (D->Host) D->EngineState=GN_ENGINE_IDLE;
  if (R==MNL_OK && D->PoisonCount) { D->PoisonCount=0; GN_SET(D,GnNamePoison,0); }
  GnSetUp(D,FALSE);
}
static int GnEngineStop(GN_DEVICE *D) {
  int R;
  GnAttempt(D,GN_STAGE_ENGINE_STOP);
  R=MnlHostStop(D->Host); D->Stops++;
  GnAfterStop(D,R);
  GnRecord(D,GN_STAGE_ENGINE_STOP,GnMnlStatus(R),R);
  return R;
}
static int GnEngineDestroy(GN_DEVICE *D) {
  int R;
  GnAttempt(D,GN_STAGE_ENGINE_DESTROY);
  R=MnlHostDestroy(D->Host);
  if (R!=MNL_E_POISONED) { D->Host=NULL; D->EngineState=GN_ENGINE_NONE; D->HostL5=FALSE; }
  GnAfterStop(D,R);
  GnRecord(D,GN_STAGE_ENGINE_DESTROY,GnMnlStatus(R),R);
  return R;
}
static int GnEngineStartCall(GN_DEVICE *D,ULONG Type) {
  int R;
  WdfSpinLockAcquire(D->FixLock);
  GnNmeaReset(&D->Nmea,D->Nmea.Tag);
  D->Trouble=D->Asserted=D->ConnAssert=D->EngineRestart=D->Silent=FALSE; D->EpochClock=0;
  WdfSpinLockRelease(D->FixLock);
  GnLowerClearL5Failure(&D->Lower);
  GnLowerAbortReads(&D->Lower,FALSE);
  D->StartType=Type;
  GnAttempt(D,GN_STAGE_ENGINE_START);
  R=MnlHostStart(D->Host,Type);
  if (R==MNL_OK) {
    /* The engine opens function 6 only when libmnl itself reports L5. */
    GN_LOWER_VIEW V;
    GnLowerView(&D->Lower,&V); D->L5Running=(V.Flags&GN_LOWER_L5_OPEN)!=0;
    D->Starts++;
  } else D->StartFailures++;
  GnRecord(D,GN_STAGE_ENGINE_START,GnMnlStatus(R),R);
  return R;
}
/* An event or the lower poll brings the work item back. */
static NTSTATUS GnWaitLower(GN_DEVICE *D) {
  WdfWaitLockAcquire(D->Gate,NULL); D->WaitLower=TRUE; D->LowerPollClock=GetTickCount64();
  WdfTimerStart(D->Timer,WDF_REL_TIMEOUT_IN_MS(GN_POLL_MS));
  WdfWaitLockRelease(D->Gate);
  return STATUS_PENDING;
}
/* STATUS_PENDING: the lower channel is not usable yet, or was reset during
 * the start. *Permanent: fault the device. */
static NTSTATUS GnEngineStart(GN_DEVICE *D,BOOLEAN *Permanent) {
  GN_LOWER_VIEW V; BOOLEAN WantL5; ULONG Type; int R;
  *Permanent=FALSE;
  /* QUERY_INFO before every start: events carry no function mask, and the
   * L5 decision follows what the supplier offers now. */
  if (!NT_SUCCESS(GnLowerQuery(&D->Lower,NULL)) || !GnLowerUsable(&D->Lower)) {
    if (!D->WaitRecorded) { D->WaitRecorded=TRUE; GnRecord(D,GN_STAGE_LOWER_QUERY,STATUS_DEVICE_NOT_READY,GN_DETAIL_LOWER_NOT_READY); }
    return GnWaitLower(D);
  }
  D->WaitRecorded=FALSE;
  WdfWaitLockAcquire(D->Gate,NULL); D->WaitLower=FALSE; WdfWaitLockRelease(D->Gate);
  GnLowerView(&D->Lower,&V);
  if (!(V.Functions&(1U<<MTK_RADIO_FUNCTION_GPS))) {
    GnRecord(D,GN_STAGE_LOWER_QUERY,STATUS_NOT_SUPPORTED,GN_DETAIL_NO_GPS_FUNCTION);
    return STATUS_NOT_SUPPORTED;
  }
  /* L5 only when enabled for this device: stock libmnl on MT6789 reports
   * no L5 capability and runs L1 only. */
  WantL5=D->EnableL5 && (V.Functions&(1U<<MTK_RADIO_FUNCTION_GPS_L5))!=0 && !D->L5Disabled;
  if (D->Host && D->HostL5!=WantL5) {
    R=GnEngineDestroy(D);
    if (D->Poisoned) { *Permanent=TRUE; return GnMnlStatus(R); }
  }
  if (!D->Host) {
    R=GnEngineCreate(D,WantL5);
    if (R!=MNL_OK) { *Permanent=GnPermanent(R) || R==MNL_E_ENGINE; return GnMnlStatus(R); }
  }
  Type=D->ColdNext?MNL_START_COLD:MNL_START_HOT;
  R=GnEngineStartCall(D,Type);
  GnLowerView(&D->Lower,&V);
  /* The engine runs L1 only when OPEN(6) fails; later sessions are built
   * for L1 until ResetEngine, so they do not wait for OPEN(6) again. */
  if (D->HostL5 && (V.Flags&GN_LOWER_L5_OPEN_FAILED) && !D->L5Disabled) {
    D->L5Disabled=TRUE;
    GnRecord(D,GN_STAGE_ENGINE_START,R==MNL_OK?STATUS_SUCCESS:GnMnlStatus(R),GN_DETAIL_L1_ONLY);
  }
  if (R==MNL_OK) {
    D->Running=TRUE; D->ColdNext=FALSE; D->EngineState=GN_ENGINE_RUNNING;
    GnSetUp(D,TRUE);
    return STATUS_SUCCESS;
  }
  if (R==MNL_E_POISONED) { GnPoison(D); *Permanent=TRUE; return GnMnlStatus(R); }
  /* Power down whatever the failed start turned on. */
  (void)GnEngineStop(D);
  if (R==MNL_E_RESET && !D->Poisoned) return GnWaitLower(D);
  *Permanent=D->Poisoned || GnPermanent(R);
  return GnMnlStatus(R);
}
/* A CONN reset, a silent engine, or the engine asked for a restart (after
 * a CONN assert when it asked for one): stop, then start again once the
 * channel is usable, for as long as a session needs the engine. Stock mnld
 * exits for it (0x602f0: NMEA monitor and MTK_GPS_MSG_NEED_RESTART) and
 * init starts it again. */
static VOID GnRecover(GN_DEVICE *D,LONG Detail) {
  int R=MNL_OK; NTSTATUS S,Assert=STATUS_SUCCESS;
  D->Recoveries++;
  GnAttempt(D,GN_STAGE_RESET_RECOVERY);
  /* TRIGGER_ASSERT names an open session: before the stop closes them. */
  if (Detail==GN_DETAIL_CONN_ASSERT) Assert=GnLowerTriggerAssert(&D->Lower);
  if (D->Host && !D->Poisoned && D->Running) R=GnEngineStop(D);
  if (D->Poisoned) return;
  D->Running=FALSE;
  GnLowerCloseAll(&D->Lower);
  S=GnLowerQuery(&D->Lower,NULL);
  GnRecord(D,GN_STAGE_RESET_RECOVERY,R!=MNL_OK?GnMnlStatus(R):!NT_SUCCESS(Assert)?Assert:S,Detail);
}
/* libmnl aborted or asserted: what it left in this process is not
 * trusted. Destroy it and restart in a new host process. */
static VOID GnEngineLost(GN_DEVICE *D) {
  int R=MNL_OK; ULONG Lost=D->PoisonCount;
  D->Recoveries++;
  GnAttempt(D,GN_STAGE_RESET_RECOVERY);
  if (D->Host && !D->Poisoned) R=GnEngineDestroy(D);
  /* A clean destroy is not a clean stop: the count keeps growing. */
  if (!D->Poisoned) { D->PoisonCount=Lost; GnPoison(D); }
  GnRecord(D,GN_STAGE_RESET_RECOVERY,R!=MNL_OK?GnMnlStatus(R):STATUS_INTERNAL_ERROR,GN_DETAIL_ASSERT);
}
/* One step towards the wanted state; TRUE when another step may follow. */
static BOOLEAN GnReconcile(GN_DEVICE *D) {
  ULONGLONG Now=GetTickCount64(); BOOLEAN Want,Trouble,Asserted,ConnAssert,Restart,Silent,Reset,Permanent; NTSTATUS S;
  if (D->Poisoned) return FALSE;
  WdfSpinLockAcquire(D->FixLock);
  Trouble=D->Trouble; Asserted=D->Asserted; ConnAssert=D->ConnAssert; Restart=D->EngineRestart; Silent=D->Silent;
  D->Trouble=D->Asserted=D->ConnAssert=D->EngineRestart=D->Silent=FALSE;
  WdfSpinLockRelease(D->FixLock);
  Reset=GnLowerTakeReset(&D->Lower);
  if (Asserted) { GnEngineLost(D); return FALSE; }
  if (Reset && !D->Running) {
    /* Already stopped and waiting for the channel, as after a CONN assert:
     * this reset is the one being waited for, not another restart. */
    WdfWaitLockAcquire(D->Gate,NULL); if (D->WaitLower) Reset=FALSE; WdfWaitLockRelease(D->Gate);
  }
  if (Trouble || (Reset && (D->Running || D->Host))) {
    GnRecover(D,ConnAssert?GN_DETAIL_CONN_ASSERT:Restart?GN_DETAIL_ENGINE_RESTART:Silent?GN_DETAIL_ENGINE_SILENT:
      Trouble?GN_DETAIL_RESET_NEEDED:GN_DETAIL_LOWER_RESET);
    return !D->Poisoned;
  }
  WdfWaitLockAcquire(D->Gate,NULL); Want=GnWantEngine(D,Now); WdfWaitLockRelease(D->Gate);
  if (Want && !D->Running) {
    S=GnEngineStart(D,&Permanent);
    if (S==STATUS_PENDING || NT_SUCCESS(S)) return FALSE;
    WdfWaitLockAcquire(D->Gate,NULL);
    if (Permanent) GnFault(D,S); else GnSessionFail(D,S);
    WdfWaitLockRelease(D->Gate);
    return FALSE;
  }
  if (!Want && D->Running) { (void)GnEngineStop(D); return FALSE; }
  if (!Want) { WdfWaitLockAcquire(D->Gate,NULL); D->WaitLower=FALSE; WdfWaitLockRelease(D->Gate); }
  return FALSE;
}
VOID GnWork(WDFWORKITEM Item) {
  GN_DEVICE *D=GnContext(WdfWorkItemGetParentObject(Item)); ULONG Round;
  if (!GnEngineAcquire(D)) {
    WdfWaitLockAcquire(D->Gate,NULL); GnSessionFail(D,STATUS_IO_TIMEOUT); WdfWaitLockRelease(D->Gate);
    GnDrainPending(D);
    return;
  }
  GnLowerRevive(&D->Lower);
  for (Round=0;Round<GN_WORK_ROUNDS && GnReconcile(D);Round++) {}
  WdfWaitLockRelease(D->EngineLock);
  GnDrainPending(D);
}

/* ---- Timer: fixes, freshness, linger and lower polling ---- */
VOID GnPoll(WDFTIMER Timer) {
  GN_DEVICE *D=GnContext(WdfTimerGetParentObject(Timer)); ULONGLONG Now=GetTickCount64();
  WDFREQUEST Complete=NULL; NTSTATUS CompleteStatus=STATUS_SUCCESS; ULONG_PTR CompleteBytes=0; BOOLEAN Took,Kick=FALSE;
  WdfSpinLockAcquire(D->FixLock);
  GnNmeaTick(&D->Nmea,Now);
  Took=GnNmeaTake(&D->Nmea,&D->Take)!=0;
  WdfSpinLockRelease(D->FixLock);
  WdfWaitLockAcquire(D->Gate,NULL);
  if (!D->Ready) goto Done;
  if (Now<D->LastClock) { GnSessionFail(D,STATUS_DATA_ERROR); Kick=TRUE; goto Again; }
  D->LastClock=Now;
  if (D->Active && !D->FinalSeen) {
    if (D->HaveEvent && !GnCachedFresh(D,Now)) GnDiscardEvent(D);
    if (Took && D->Take.Tag==D->Lease && Now>=D->Take.ArrivalMs && Now-D->Take.ArrivalMs<=GN_FIX_MAX_AGE_MS) {
      RtlCopyMemory(&D->Fix,&D->Take,sizeof(D->Fix)); D->HaveFix=TRUE; D->Fixes++;
      GnPublish(D,GnFinalFix(D,&D->Fix,Now));
    } else if (GnDeadline(D,Now)) {
      if (D->HaveFix && Now>=D->Fix.ArrivalMs && Now-D->Fix.ArrivalMs<=GN_FIX_MAX_AGE_MS)
        GnPublish(D,TRUE);
      else
        GnPublishTimeout(D,Now);
    }
    if (D->HaveEvent && NT_SUCCESS(WdfIoQueueRetrieveNextRequest(D->Waiters,&Complete)))
      CompleteStatus=GnDeliver(D,Complete,&CompleteBytes);
    /* One fix satisfies one GET; after the final fix no later fix can. */
    if (D->FinalSeen) { GnQueueDrain(D,STATUS_NO_MORE_ENTRIES); D->IdleSince=Now; Kick=TRUE; }
  }
  if ((D->WaitLower || (D->EngineUp && !GnLowerWatching(&D->Lower))) && Now-D->LowerPollClock>=GN_LOWER_POLL_MS) {
    /* Re-query a resetting supplier; re-arm a WAIT_EVENT that failed. */
    D->LowerPollClock=Now; Kick=TRUE;
  }
  if (D->EngineUp && !GnWantEngine(D,Now)) Kick=TRUE;
  if (D->EngineUp) {
    /* Like mnld's monitor: armed by every epoch, never before the first. */
    WdfSpinLockAcquire(D->FixLock);
    if (D->EpochClock && Now>=D->EpochClock+GN_ENGINE_SILENCE_MS) { D->EpochClock=0; D->Trouble=D->Silent=TRUE; Kick=TRUE; }
    WdfSpinLockRelease(D->FixLock);
  }
Again:
  if ((D->Active && !D->FinalSeen) || D->EngineUp || D->WaitLower) WdfTimerStart(D->Timer,WDF_REL_TIMEOUT_IN_MS(GN_POLL_MS));
Done:
  WdfWaitLockRelease(D->Gate);
  if (Complete) WdfRequestCompleteWithInformation(Complete,CompleteStatus,CompleteBytes);
  if (Kick) WdfWorkItemEnqueue(D->Work);
  GnDrainPending(D);
}

/* ---- DDI ---- */
static BOOLEAN GnSessionValid(const GNSS_FIXSESSION_PARAM *P,SIZE_T Length) {
  return Length==sizeof(*P) && P->Size==sizeof(*P) && P->Version==GNSS_DRIVER_VERSION_6 &&
    P->SessionType==GNSS_FixSession_SingleShot && !(P->FixLevelOfDetails&~7U) &&
    P->HorizontalConfidence<=100U && P->SingleShotParam.Size==sizeof(P->SingleShotParam) &&
    P->SingleShotParam.Version==GNSS_DRIVER_VERSION_6;
}
static BOOLEAN GnCommandValid(const GNSS_DRIVERCOMMAND_PARAM *P,SIZE_T Length) {
  ULONG Prefix=FIELD_OFFSET(GNSS_DRIVERCOMMAND_PARAM,CommandData);
  return Length>=Prefix && Length<=Prefix+256U && P->Size==Length && P->Version==GNSS_DRIVER_VERSION_6 &&
    !P->Reserved && P->CommandDataSize<=Length-Prefix;
}
static VOID GnWide(WCHAR *To,ULONG Capacity,PCWSTR From) {
  ULONG I;
  for (I=0;I+1<Capacity && From[I];I++) To[I]=From[I];
  To[I]=0;
}
static VOID GnHex(WCHAR *To,ULONG Value) {
  static const WCHAR Digits[]=L"0123456789ABCDEF"; ULONG I;
  To[0]=L'0'; To[1]=L'x';
  for (I=0;I<8;I++) To[2+I]=Digits[(Value>>(28-4*I))&15U];
  To[10]=0;
}
static NTSTATUS GnStartSession(GN_DEVICE *D,const GNSS_FIXSESSION_PARAM *P,BOOLEAN Modify) {
  if (!D->PlatformKnown || !D->Enabled || D->Faulted) return STATUS_DEVICE_NOT_READY;
  if (Modify ? (!D->Active || D->Session.FixSessionID!=P->FixSessionID) : D->Active) return STATUS_DEVICE_BUSY;
  if (Modify) { GnDiscardEvent(D); GnQueueDrain(D,STATUS_CANCELLED); }
  D->Lease++;
  GnClear(D);
  RtlCopyMemory(&D->Session,P,sizeof(D->Session));
  D->Active=TRUE; D->StartClock=D->LastClock=GetTickCount64(); D->IdleSince=0; D->Sessions++;
  WdfSpinLockAcquire(D->FixLock);
  GnNmeaReset(&D->Nmea,D->Lease);
  WdfSpinLockRelease(D->FixLock);
  WdfTimerStart(D->Timer,WDF_REL_TIMEOUT_IN_MS(1));
  return STATUS_SUCCESS;
}
/* SetLocationServiceEnabled; the engine follows through the work item. */
static NTSTATUS GnLocationCommand(GN_DEVICE *D,const GNSS_DRIVERCOMMAND_PARAM *P) {
  BOOL Enable;
  if (P->CommandDataSize!=sizeof(Enable)) return STATUS_INVALID_PARAMETER;
  RtlCopyMemory(&Enable,P->CommandData,sizeof(Enable));
  if (Enable!=FALSE && Enable!=TRUE) return STATUS_INVALID_PARAMETER;
  if (Enable && D->Faulted) return STATUS_DEVICE_NOT_READY;
  D->Enabled=(BOOLEAN)Enable;
  if (!Enable) { GnEndSession(D,STATUS_CANCELLED); D->IdleSince=0; }
  return STATUS_SUCCESS;
}
static BOOLEAN GnOwned(GN_DEVICE *D,WDFREQUEST R) {
  return D->Ready && D->Owner && WdfRequestGetFileObject(R)==D->Owner;
}
/* ResetEngine, ClearAgnssData and INJECT_AGNSS call the engine: EngineLock
 * first, then Gate. */
static NTSTATUS GnEngineCommand(GN_DEVICE *D,WDFREQUEST R,const GNSS_DRIVERCOMMAND_PARAM *P) {
  NTSTATUS S=STATUS_SUCCESS; int Result=MNL_OK;
  WdfWaitLockAcquire(D->Gate,NULL);
  if (!GnOwned(D,R)) S=STATUS_DEVICE_NOT_READY;
  else if (!D->PlatformKnown) S=STATUS_INVALID_DEVICE_STATE;
  else if (P->CommandType==GNSS_ClearAgnssData && D->Faulted) S=STATUS_DEVICE_NOT_READY;
  else if (P->CommandType==GNSS_ResetEngine) { GnEndSession(D,STATUS_CANCELLED); D->IdleSince=0; }
  WdfWaitLockRelease(D->Gate);
  if (!NT_SUCCESS(S)) return S;
  if (P->CommandType==GNSS_ResetEngine) {
    if (D->Poisoned) return STATUS_INTERNAL_ERROR;
    if (D->Host) Result=GnEngineDestroy(D);
    if (D->Poisoned) return GnMnlStatus(Result);
    D->L5Disabled=FALSE;
    WdfWaitLockAcquire(D->Gate,NULL); D->Faulted=FALSE; D->FaultStatus=STATUS_SUCCESS; WdfWaitLockRelease(D->Gate);
    return STATUS_SUCCESS;
  }
  /* ClearAgnssData: drop aiding data now if an engine exists; the next
   * start is cold either way. */
  D->ColdNext=TRUE;
  if (D->Host && !D->Poisoned) {
    GnAttempt(D,GN_STAGE_DELETE_AIDING);
    Result=MnlHostDeleteAidingData(D->Host,MNL_AIDING_ALL); D->DeleteAiding++;
    GnRecord(D,GN_STAGE_DELETE_AIDING,GnMnlStatus(Result),Result);
  }
  return GnMnlStatus(Result);
}
/* Milliseconds of QueryPerformanceCounter, the engine's monotonic clock. */
static int64_t GnMonotonicMs(void) {
  LARGE_INTEGER C,F; uint64_t Count,Frequency;
  QueryPerformanceCounter(&C); QueryPerformanceFrequency(&F);
  Count=(uint64_t)C.QuadPart; Frequency=(uint64_t)F.QuadPart;
  return (int64_t)(Count/Frequency*1000U+Count%Frequency*1000U/Frequency);
}
/* Arrival: when the request reached the driver, on the engine's clock; the
 * injected UTC time was valid then. */
static NTSTATUS GnInject(GN_DEVICE *D,WDFREQUEST R,const GNSS_AGNSS_INJECT *P,SIZE_T Length,int64_t Arrival) {
  SIZE_T Head=FIELD_OFFSET(GNSS_AGNSS_INJECT,Time); NTSTATUS S=STATUS_SUCCESS; int Result; BOOLEAN Supplied;
  if (Length<Head || P->Size>Length || P->Size<Head || P->Version!=GNSS_DRIVER_VERSION_6) return STATUS_INVALID_PARAMETER;
  if (P->InjectionType==GNSS_AGNSS_TimeInjection) {
    if (P->InjectionDataSize!=sizeof(P->Time) || P->Size<Head+sizeof(P->Time)) return STATUS_INVALID_PARAMETER;
  } else if (P->InjectionType==GNSS_AGNSS_PositionInjection) {
    if (P->InjectionDataSize!=sizeof(P->Position) || P->Size<Head+sizeof(P->Position)) return STATUS_INVALID_PARAMETER;
  } else return STATUS_NOT_SUPPORTED;
  WdfWaitLockAcquire(D->Gate,NULL);
  if (!GnOwned(D,R)) S=STATUS_DEVICE_NOT_READY;
  else if (!D->PlatformKnown) S=STATUS_INVALID_DEVICE_STATE;
  WdfWaitLockRelease(D->Gate);
  if (!NT_SUCCESS(S)) return S;
  Supplied=NT_SUCCESS(P->InjectionStatus);
  if (P->InjectionType==GNSS_AGNSS_TimeInjection) {
    const GNSS_AGNSS_INJECTTIME *T=&P->Time; ULONGLONG Stamp; int64_t Ms;
    if (!Supplied) return STATUS_SUCCESS;  /* the platform had no time to give */
    if (T->Size!=sizeof(*T) || T->Version!=GNSS_DRIVER_VERSION_6) return STATUS_INVALID_PARAMETER;
    Stamp=((ULONGLONG)T->UtcTime.dwHighDateTime<<32)|T->UtcTime.dwLowDateTime;
    if (Stamp<GN_FILETIME_1970) return STATUS_INVALID_PARAMETER;
    Ms=(int64_t)((Stamp-GN_FILETIME_1970)/10000U);
    if (Ms<GN_NMEA_MIN_UTC_MS) return STATUS_INVALID_PARAMETER;
    if (!D->Host || D->Poisoned) return STATUS_DEVICE_NOT_READY;
    GnAttempt(D,GN_STAGE_INJECT);
    Result=MnlHostInjectTime(D->Host,Ms,Arrival,T->TimeUncertainty);
    D->InjectTime++;
  } else {
    const GNSS_AGNSS_INJECTPOSITION *Q=&P->Position; ULONG Confidence; double Radius;
    if (!Supplied) return STATUS_SUCCESS;
    if (Q->Size!=sizeof(*Q) || Q->Version!=GNSS_DRIVER_VERSION_6 || Q->Age>GN_INJECT_MAX_AGE_S ||
        !GnFinite(Q->BasicData.Latitude) || Q->BasicData.Latitude<-90.0 || Q->BasicData.Latitude>90.0 ||
        !GnFinite(Q->BasicData.Longitude) || Q->BasicData.Longitude<-180.0 || Q->BasicData.Longitude>180.0 ||
        !Q->AccuracyData.HorizontalAccuracy) return STATUS_INVALID_PARAMETER;
    /* The engine takes a 68 % radius. */
    Confidence=Q->AccuracyData.HorizontalConfidence;
    if (!Confidence || Confidence>99U) Confidence=95U;
    Radius=(double)Q->AccuracyData.HorizontalAccuracy*GnScale[68]/GnScale[Confidence];
    if (!D->Host || D->Poisoned) return STATUS_DEVICE_NOT_READY;
    GnAttempt(D,GN_STAGE_INJECT);
    Result=MnlHostInjectLocation(D->Host,Q->BasicData.Latitude,Q->BasicData.Longitude,Radius);
    D->InjectPosition++;
  }
  GnRecord(D,GN_STAGE_INJECT,GnMnlStatus(Result),Result);
  if (Result==MNL_E_TIMEOUT) {
    /* The engine was busy and kept nothing: ask for the data again. */
    WDFREQUEST Done[2]; ULONG_PTR Bytes[2]; ULONG Count=0;
    WdfWaitLockAcquire(D->Gate,NULL);
    if (D->EngineUp && D->AgnssPlatform) {
      D->AgnssWant|=P->InjectionType==GNSS_AGNSS_TimeInjection?GN_AGNSS_TIME:GN_AGNSS_POSITION;
      Count=GnAgnssServe(D,Done,Bytes,2);
    }
    WdfWaitLockRelease(D->Gate);
    GnCompleteListeners(Done,Bytes,Count);
  }
  return GnMnlStatus(Result);
}
static VOID GnEngineIoctl(GN_DEVICE *D,WDFREQUEST R,size_t InputLength,ULONG Code) {
  PVOID Input=NULL; NTSTATUS S; int64_t Arrival=GnMonotonicMs();
  S=InputLength?WdfRequestRetrieveInputBuffer(R,InputLength,&Input,NULL):STATUS_INVALID_PARAMETER;
  if (NT_SUCCESS(S)) {
    if (!GnEngineAcquire(D)) S=STATUS_DEVICE_BUSY;
    else {
      S=Code==IOCTL_GNSS_INJECT_AGNSS?GnInject(D,R,Input,InputLength,Arrival):GnEngineCommand(D,R,Input);
      WdfWaitLockRelease(D->EngineLock);
    }
  }
  WdfWorkItemEnqueue(D->Work);
  GnDrainPending(D);
  WdfRequestComplete(R,S);
}
VOID GnIoctl(WDFQUEUE Queue,WDFREQUEST R,size_t OutputLength,size_t InputLength,ULONG Code) {
  GN_DEVICE *D=GnContext(WdfIoQueueGetDevice(Queue)); NTSTATUS S=STATUS_INVALID_DEVICE_REQUEST;
  PVOID Input=NULL,Output=NULL; ULONG Id,Queued=0; ULONG_PTR Bytes=0; BOOLEAN Kick=FALSE;
  UNREFERENCED_PARAMETER(OutputLength);
  if (Code==IOCTL_GNSS_INJECT_AGNSS) { GnEngineIoctl(D,R,InputLength,Code); return; }
  if (Code==IOCTL_GNSS_SEND_DRIVERCOMMAND) {
    GNSS_DRIVERCOMMAND_PARAM *P;
    if (!InputLength || !NT_SUCCESS(WdfRequestRetrieveInputBuffer(R,InputLength,&Input,NULL))) { WdfRequestComplete(R,STATUS_INVALID_PARAMETER); return; }
    P=Input;
    if (!GnCommandValid(P,InputLength)) { WdfRequestComplete(R,STATUS_INVALID_PARAMETER); return; }
    if (P->CommandType==GNSS_ResetEngine || P->CommandType==GNSS_ClearAgnssData) { GnEngineIoctl(D,R,InputLength,Code); return; }
  }
  WdfWaitLockAcquire(D->Gate,NULL);
  if (!GnOwned(D,R)) { S=STATUS_DEVICE_NOT_READY; goto Done; }
  if (InputLength && !Input) { S=WdfRequestRetrieveInputBuffer(R,InputLength,&Input,NULL); if (!NT_SUCCESS(S)) goto Done; }
  switch (Code) {
    case IOCTL_GNSS_SEND_PLATFORM_CAPABILITY: {
      GNSS_PLATFORM_CAPABILITY *P=Input;
      if (InputLength!=sizeof(*P)) { S=STATUS_INVALID_PARAMETER; break; }
      if (P->Size!=sizeof(*P) || P->Version<GNSS_DRIVER_VERSION_6 ||
          (P->SupportAgnssInjection!=FALSE && P->SupportAgnssInjection!=TRUE)) { S=STATUS_NOT_SUPPORTED; break; }
      D->PlatformKnown=TRUE; D->AgnssPlatform=P->SupportAgnssInjection!=FALSE; S=STATUS_SUCCESS; break;
    }
    case IOCTL_GNSS_GET_DEVICE_CAPABILITY: {
      GNSS_DEVICE_CAPABILITY *C;
      if (InputLength) { S=STATUS_INVALID_PARAMETER; break; }
      S=WdfRequestRetrieveOutputBuffer(R,sizeof(*C),&Output,NULL); if (!NT_SUCCESS(S)) break;
      /* Single-shot, one session, no tracking, geofencing, SUPL, blob
       * assistance or breadcrumbs. Time and position injection need no
       * capability bit; the driver asks for them through LISTEN_AGNSS. */
      C=Output; RtlZeroMemory(C,sizeof(*C)); C->Size=sizeof(*C); C->Version=GNSS_DRIVER_VERSION_6;
      C->GnssBreadCrumbPayloadVersion=BREADCRUMBING_UNSUPPORTED;
      Bytes=sizeof(*C); break;
    }
    case IOCTL_GNSS_GET_CHIPSETINFO: {
      GNSS_CHIPSETINFO *C; ULONG Firmware;
      if (InputLength) { S=STATUS_INVALID_PARAMETER; break; }
      S=WdfRequestRetrieveOutputBuffer(R,sizeof(*C),&Output,NULL); if (!NT_SUCCESS(S)) break;
      WdfSpinLockAcquire(D->Lower.Lock); Firmware=D->Lower.Info.IcFwVersion; WdfSpinLockRelease(D->Lower.Lock);
      C=Output; RtlZeroMemory(C,sizeof(*C)); C->Size=sizeof(*C); C->Version=GNSS_DRIVER_VERSION_6;
      GnWide(C->ManufacturerID,RTL_NUMBER_OF(C->ManufacturerID),L"MediaTek");
      GnWide(C->HardwareID,RTL_NUMBER_OF(C->HardwareID),D->L5Active?L"MT6789 GNSS L1+L5":L"MT6789 GNSS L1");
      GnHex(C->FirmwareVersion,Firmware);
      Bytes=sizeof(*C); break;
    }
    case IOCTL_GNSS_SEND_DRIVERCOMMAND: {
      GNSS_DRIVERCOMMAND_PARAM *P=Input;
      if (!D->PlatformKnown) { S=STATUS_INVALID_DEVICE_STATE; break; }
      if (P->CommandType!=GNSS_SetLocationServiceEnabled) { S=STATUS_NOT_SUPPORTED; break; }
      S=GnLocationCommand(D,P); Kick=TRUE; break;
    }
    case IOCTL_GNSS_START_FIXSESSION:
    case IOCTL_GNSS_MODIFY_FIXSESSION:
      if (!D->PlatformKnown || !D->Enabled || D->Faulted) { S=STATUS_DEVICE_NOT_READY; break; }
      if (!Input || !GnSessionValid(Input,InputLength)) { S=STATUS_INVALID_PARAMETER; break; }
      S=GnStartSession(D,Input,Code==IOCTL_GNSS_MODIFY_FIXSESSION); Kick=NT_SUCCESS(S); break;
    case IOCTL_GNSS_STOP_FIXSESSION: {
      GNSS_STOPFIXSESSION_PARAM *P=Input;
      if (InputLength!=sizeof(*P) || P->Size!=InputLength || P->Version!=GNSS_DRIVER_VERSION_6) { S=STATUS_INVALID_PARAMETER; break; }
      if (!D->Active || P->FixSessionID!=D->Session.FixSessionID) { S=STATUS_INVALID_PARAMETER; break; }
      GnEndSession(D,STATUS_CANCELLED); Kick=TRUE; S=STATUS_SUCCESS; break;
    }
    case IOCTL_GNSS_GET_FIXDATA:
      if (InputLength!=sizeof(Id)) { S=STATUS_INVALID_PARAMETER; break; }
      RtlCopyMemory(&Id,Input,sizeof(Id));
      if (!D->Active || !D->Enabled || Id!=D->Session.FixSessionID) { S=STATUS_INVALID_DEVICE_STATE; break; }
      S=WdfRequestRetrieveOutputBuffer(R,sizeof(D->Event),&Output,NULL); if (!NT_SUCCESS(S)) break;
      if (!NT_SUCCESS(D->SessionStatus)) { S=D->SessionStatus; break; }
      (void)WdfIoQueueGetState(D->Waiters,&Queued,NULL);
      if (Queued>=GN_MAX_PENDING_FIX_REQUESTS) { S=STATUS_DEVICE_BUSY; break; }
      S=GnDeliver(D,R,&Bytes);
      if (S!=STATUS_NO_MORE_ENTRIES) break;
      if (D->FinalSeen) break;
      S=WdfRequestForwardToIoQueue(R,D->Waiters);
      if (NT_SUCCESS(S)) { WdfWaitLockRelease(D->Gate); GnDrainPending(D); return; }
      break;
    case IOCTL_GNSS_LISTEN_AGNSS:
      if (InputLength) { S=STATUS_INVALID_PARAMETER; break; }
      if (!D->PlatformKnown) { S=STATUS_INVALID_DEVICE_STATE; break; }
      S=WdfRequestRetrieveOutputBuffer(R,sizeof(GNSS_EVENT),&Output,NULL); if (!NT_SUCCESS(S)) break;
      if (GnAgnssFill(D,R,&Bytes)) { S=STATUS_SUCCESS; break; }
      (void)WdfIoQueueGetState(D->Listeners,&Queued,NULL);
      if (Queued>=GN_MAX_PENDING_LISTENERS) { S=STATUS_DEVICE_BUSY; break; }
      S=WdfRequestForwardToIoQueue(R,D->Listeners);
      if (NT_SUCCESS(S)) { WdfWaitLockRelease(D->Gate); GnDrainPending(D); return; }
      break;
    default:S=STATUS_NOT_SUPPORTED; break;
  }
Done:
  WdfWaitLockRelease(D->Gate);
  if (Kick) WdfWorkItemEnqueue(D->Work);
  GnDrainPending(D);
  WdfRequestCompleteWithInformation(R,S,Bytes);
}

/* ---- Device lifetime ---- */
static NTSTATUS GnUtf8(PCWSTR From,ULONG Length,CHAR *To,ULONG Capacity) {
  int N;
  if (!Length) return STATUS_OBJECT_PATH_INVALID;
  N=WideCharToMultiByte(CP_UTF8,0,From,(int)Length,To,(int)Capacity-1,NULL,NULL);
  if (N<=0 || (ULONG)N>=Capacity) return STATUS_NAME_TOO_LONG;
  To[N]=0;
  return STATUS_SUCCESS;
}
/* libmnl.so and MNL_Config.xml are staged next to this DLL; the engine's
 * writable directory is the driver's own data directory. */
static NTSTATUS GnLoadImage(GN_DEVICE *D) {
  WCHAR Path[GN_PATH]; static const WCHAR Name[]=L"libmnl.so"; HMODULE Module; DWORD N,I,Slash=0,Got=0;
  HANDLE File; LARGE_INTEGER Size; WDFSTRING Data; UNICODE_STRING U; NTSTATUS S;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      (LPCWSTR)(ULONG_PTR)&GnDeviceAdd,&Module)) return STATUS_DLL_NOT_FOUND;
  N=GetModuleFileNameW(Module,Path,GN_PATH);
  if (!N || N>=GN_PATH) return STATUS_NAME_TOO_LONG;
  for (I=0;I<N;I++) if (Path[I]==L'\\') Slash=I;
  if (!Slash || Slash+1U+RTL_NUMBER_OF(Name)>GN_PATH) return STATUS_OBJECT_PATH_INVALID;
  S=GnUtf8(Path,Slash,D->ConfigDirectory,sizeof(D->ConfigDirectory));
  if (!NT_SUCCESS(S)) return S;
  RtlCopyMemory(&Path[Slash+1U],Name,sizeof(Name));
  S=WdfStringCreate(NULL,WDF_NO_OBJECT_ATTRIBUTES,&Data);
  if (!NT_SUCCESS(S)) return S;
  S=WdfDriverRetrieveDriverDataDirectoryString(WdfGetDriver(),Data);
  if (NT_SUCCESS(S)) {
    WdfStringGetUnicodeString(Data,&U);
    S=GnUtf8(U.Buffer,U.Length/sizeof(WCHAR),D->DataDirectory,sizeof(D->DataDirectory));
  }
  WdfObjectDelete(Data);
  if (!NT_SUCCESS(S)) return S;
  File=CreateFileW(Path,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
  if (File==INVALID_HANDLE_VALUE) return STATUS_OBJECT_NAME_NOT_FOUND;
  S=STATUS_SUCCESS;
  if (!GetFileSizeEx(File,&Size) || Size.QuadPart<=0 || Size.QuadPart>GN_IMAGE_MAX) S=STATUS_INVALID_IMAGE_FORMAT;
  if (NT_SUCCESS(S)) {
    D->Image=HeapAlloc(GetProcessHeap(),0,(SIZE_T)Size.QuadPart);
    if (!D->Image) S=STATUS_INSUFFICIENT_RESOURCES;
  }
  if (NT_SUCCESS(S) && (!ReadFile(File,D->Image,(DWORD)Size.QuadPart,&Got,NULL) || Got!=(DWORD)Size.QuadPart)) S=STATUS_INVALID_IMAGE_FORMAT;
  CloseHandle(File);
  if (!NT_SUCCESS(S)) {
    if (D->Image) HeapFree(GetProcessHeap(),0,D->Image);
    D->Image=NULL; return S;
  }
  D->ImageSize=(SIZE_T)Size.QuadPart;
  return STATUS_SUCCESS;
}
NTSTATUS GnD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  GN_DEVICE *D=GnContext(Device); NTSTATUS S; GN_LOWER_VIEW V;
  UNREFERENCED_PARAMETER(Previous);
  if (!GnEngineAcquire(D)) return (NTSTATUS)T70_TRACE_RESULT(STATUS_IO_TIMEOUT);
  if (!D->Image) {
    /* Engines that did not stop in earlier host processes. */
    D->PoisonCount=GnGetULong(D,GnNamePoison,sizeof(GnNamePoison));
    D->EnableL5=GnGetULong(D,GnNameEnableL5,sizeof(GnNameEnableL5))==1U;
    GnAttempt(D,GN_STAGE_IMAGE_LOAD);
    S=GnLoadImage(D);
    GnRecord(D,GN_STAGE_IMAGE_LOAD,S,GN_DETAIL_NONE);
    if (!NT_SUCCESS(S)) goto Done;
  }
  GnAttempt(D,GN_STAGE_LOWER_OPEN);
  S=GnLowerOpenTarget(&D->Lower);
  GnRecord(D,GN_STAGE_LOWER_OPEN,S,GN_DETAIL_NONE);
  if (!NT_SUCCESS(S)) goto Done;
  /* The first transport attach's RESET_END is not replayed to a file
   * opened later: read the current state now. */
  GnAttempt(D,GN_STAGE_LOWER_QUERY);
  S=GnLowerQuery(&D->Lower,NULL);
  GnLowerView(&D->Lower,&V);
  GnRecord(D,GN_STAGE_LOWER_QUERY,S,!NT_SUCCESS(S)?GN_DETAIL_NONE:
    V.State!=MTK_RADIO_STATE_READY?GN_DETAIL_LOWER_NOT_READY:
    !(V.Functions&(1U<<MTK_RADIO_FUNCTION_GPS))?GN_DETAIL_NO_GPS_FUNCTION:GN_DETAIL_NONE);
  if (!NT_SUCCESS(S)) { GnLowerCloseTarget(&D->Lower); goto Done; }
  WdfWaitLockAcquire(D->Gate,NULL);
  D->Ready=TRUE; D->Active=FALSE; D->EngineUp=FALSE; D->WaitLower=FALSE; GnClear(D);
  WdfWaitLockRelease(D->Gate);
Done:
  WdfWaitLockRelease(D->EngineLock);
  return (NTSTATUS)T70_TRACE_RESULT(S);
}
NTSTATUS GnD0Exit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  GN_DEVICE *D=GnContext(Device); int R=MNL_OK;
  WdfWaitLockAcquire(D->Gate,NULL);
  D->Ready=FALSE; GnEndSession(D,STATUS_POWER_STATE_INVALID); D->IdleSince=0; D->WaitLower=FALSE;
  D->AgnssWant=0; GnListenDrain(D,STATUS_POWER_STATE_INVALID);
  WdfWaitLockRelease(D->Gate);
  WdfTimerStop(D->Timer,TRUE);
  WdfWorkItemFlush(D->Work);
  if (!GnEngineAcquire(D)) {
    GnDrainPending(D);
    WdfDeviceSetFailed(D->Device,WdfDeviceFailedAttemptRestart);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_IO_TIMEOUT);
  }
  GnAttempt(D,GN_STAGE_D0_EXIT);
  if (D->Host && !D->Poisoned && D->Running) R=GnEngineStop(D);
  GnLowerCloseAll(&D->Lower);
  GnLowerCloseTarget(&D->Lower);
  GnRecord(D,GN_STAGE_D0_EXIT,GnMnlStatus(R),R);
  WdfWaitLockRelease(D->EngineLock);
  GnDrainPending(D);
  /* Only an engine that cannot be used again fails the device; closing the
   * target ended the sessions, so any other stop error is only recorded. */
  return (NTSTATUS)T70_TRACE_RESULT(D->Poisoned?GnMnlStatus(R):STATUS_SUCCESS);
}
/* MSDN EVT_WDF_DEVICE_D0_EXIT: removal cleanup belongs here, not under
 * WdfPowerDeviceD3Final (a device removed in Dx gets no second D0Exit). */
NTSTATUS GnReleaseHardware(WDFDEVICE Device,WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
  GN_DEVICE *D=GnContext(Device);
  UNREFERENCED_PARAMETER(Translated);
  if (!GnEngineAcquire(D)) return (NTSTATUS)T70_TRACE_RESULT(STATUS_IO_TIMEOUT);
  if (D->Host && !D->Poisoned) (void)GnEngineDestroy(D);
  WdfWaitLockRelease(D->EngineLock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}
VOID GnRemoved(WDFDEVICE Device) {
  GN_DEVICE *D=GnContext(Device);
  WdfWaitLockAcquire(D->Gate,NULL);
  D->Ready=FALSE; D->Faulted=TRUE; D->FaultStatus=STATUS_DEVICE_REMOVED;
  GnEndSession(D,STATUS_DEVICE_REMOVED); D->IdleSince=0; D->AgnssWant=0;
  GnListenDrain(D,STATUS_DEVICE_REMOVED);
  WdfWaitLockRelease(D->Gate);
  WdfTimerStop(D->Timer,TRUE);
  GnDrainPending(D);
}
VOID GnFileCreate(WDFDEVICE Device,WDFREQUEST R,WDFFILEOBJECT File) {
  GN_DEVICE *D=GnContext(Device); NTSTATUS S=STATUS_DEVICE_NOT_READY;
  WdfWaitLockAcquire(D->Gate,NULL);
  if (D->Ready && !D->Owner && !D->DrainPending && !D->ListenDrainPending) {
    D->Owner=File; D->PlatformKnown=FALSE; D->AgnssPlatform=FALSE; D->Enabled=FALSE; S=STATUS_SUCCESS;
  }
  WdfWaitLockRelease(D->Gate);
  WdfRequestComplete(R,S);
}
VOID GnFileCleanup(WDFFILEOBJECT File) {
  GN_DEVICE *D=GnContext(WdfFileObjectGetDevice(File)); BOOLEAN Kick=FALSE;
  WdfWaitLockAcquire(D->Gate,NULL);
  if (D->Owner==File) {
    D->Enabled=FALSE; GnEndSession(D,STATUS_CANCELLED); D->IdleSince=0;
    D->AgnssWant=0; GnListenDrain(D,STATUS_CANCELLED);
    D->Owner=NULL; D->PlatformKnown=FALSE; D->AgnssPlatform=FALSE; Kick=TRUE;
  }
  WdfWaitLockRelease(D->Gate);
  if (Kick) WdfWorkItemEnqueue(D->Work);
  GnDrainPending(D);
}
VOID GnDeviceCleanup(WDFOBJECT Object) {
  GN_DEVICE *D=GnContext(Object);
  /* A poisoned engine may still execute the image; the process goes away
   * with it. */
  if (D->Image && !D->Host) { HeapFree(GetProcessHeap(),0,D->Image); D->Image=NULL; }
}
NTSTATUS GnDeviceAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
    T70_TRACE_ENTRY();
  WDFDEVICE Device; GN_DEVICE *D; NTSTATUS S; WDF_OBJECT_ATTRIBUTES A;
  WDF_PNPPOWER_EVENT_CALLBACKS P; WDF_FILEOBJECT_CONFIG F; WDF_IO_QUEUE_CONFIG Q; WDF_TIMER_CONFIG T; WDF_WORKITEM_CONFIG W;
  UNREFERENCED_PARAMETER(Driver);
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&P); P.EvtDeviceD0Entry=GnD0Entry; P.EvtDeviceD0Exit=GnD0Exit;
  P.EvtDeviceReleaseHardware=GnReleaseHardware; P.EvtDeviceSurpriseRemoval=GnRemoved;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init,&P);
  WDF_FILEOBJECT_CONFIG_INIT(&F,GnFileCreate,NULL,GnFileCleanup); WdfDeviceInitSetFileObjectConfig(Init,&F,WDF_NO_OBJECT_ATTRIBUTES);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,GN_DEVICE); A.ExecutionLevel=WdfExecutionLevelPassive;
  A.SynchronizationScope=WdfSynchronizationScopeNone; A.EvtCleanupCallback=GnDeviceCleanup;
  S=WdfDeviceCreate(&Init,&A,&Device); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  D=GnContext(Device); D->Device=Device; D->SessionStatus=STATUS_SUCCESS;
  GnNmeaInit(&D->Nmea);
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  S=WdfWaitLockCreate(&A,&D->Gate); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  S=WdfWaitLockCreate(&A,&D->EngineLock); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  S=WdfSpinLockCreate(&A,&D->FixLock); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  S=GnLowerCreate(&D->Lower,Device,GnLowerChanged,D); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  WDF_IO_QUEUE_CONFIG_INIT(&Q,WdfIoQueueDispatchManual); Q.PowerManaged=WdfFalse;
  S=WdfIoQueueCreate(Device,&Q,WDF_NO_OBJECT_ATTRIBUTES,&D->Waiters); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  S=WdfIoQueueCreate(Device,&Q,WDF_NO_OBJECT_ATTRIBUTES,&D->Listeners); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  WDF_TIMER_CONFIG_INIT(&T,GnPoll); T.AutomaticSerialization=FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device; A.ExecutionLevel=WdfExecutionLevelPassive;
  S=WdfTimerCreate(&T,&A,&D->Timer); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  WDF_WORKITEM_CONFIG_INIT(&W,GnWork); W.AutomaticSerialization=FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  S=WdfWorkItemCreate(&W,&A,&D->Work); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Q,WdfIoQueueDispatchSequential); Q.PowerManaged=WdfFalse; Q.EvtIoDeviceControl=GnIoctl;
  S=WdfIoQueueCreate(Device,&Q,WDF_NO_OBJECT_ATTRIBUTES,NULL); if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDeviceCreateDeviceInterface(Device,&GUID_DEVINTERFACE_GNSS,NULL));
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver,PUNICODE_STRING Path) {
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config; WDF_DRIVER_CONFIG_INIT(&Config,GnDeviceAdd);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver,Path,WDF_NO_OBJECT_ATTRIBUTES,&Config,WDF_NO_HANDLE));
}

void __cdecl __security_init_cookie(void);
BOOL WINAPI GnDllMain(HINSTANCE Instance,DWORD Reason,LPVOID Reserved) {
  UNREFERENCED_PARAMETER(Instance); UNREFERENCED_PARAMETER(Reserved);
  if (Reason==DLL_PROCESS_ATTACH) __security_init_cookie();
  return TRUE;
}

#undef T70_TRACE_DRIVER
