/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PmicPrm.h"
#if defined(MTK_PMIC_PRM_HOST_TEST)
#include "PmicPrmHostShim.h"
#else
#include <ntddk.h>
#include <prminterface.h>
#endif
#include <Library/MtkPmicBroker.h>
#include <Library/MtkGaugeCore.h>
#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

/* Measure broker deadlines with the precise counter. The coarse clock can
 * report a whole tick after a short invocation, and a timeout on an accepted
 * job quarantines the client. Tests substitute the clock through PMIC_PRM_NOW. */
#ifdef PMIC_PRM_NOW
#define PmicNow() PMIC_PRM_NOW()
#else
static ULONGLONG PmicNow(void)
{
    ULONG64 Qpc;
    return KeQueryInterruptTimePrecise(&Qpc);
}
#endif
#define PMIC_PRM_TIMEOUT_100NS 100000ULL
#define PMIC_PRM_POLL_DELAY_US 10U
#define PMIC_PRM_MAX_POLLS 1000U
#define PMIC_PRM_MAX_RESUMES MTK_PMIC_BROKER_MAX_RESUMES
#define PMIC_PRM_CONTENDED_PAUSE_100NS 10000LL
#define PMIC_PRM_CONTENDED_LIMIT_100NS 500000ULL
#define PMIC_KEY_STATUS_ADDRESS 0x91CU
#define PMIC_KEY_IRQ_ENABLE_ADDRESS 0x910U
#define PMIC_KEY_IRQ_ENABLE_MASK 0x5U
#define PMIC_KEY_IRQ_CAPABILITIES \
    (MTK_PMIC_BROKER_CAP_KEY_IRQ_LEASE | MTK_PMIC_BROKER_CAP_CAPTURED_KEY_ACK)
#define PMIC_AUXADC_REQUEST_ADDRESS 0x1108U
#define PMIC_AUXADC_BIF_VOLTAGE_ADDRESS 0x109EU
#define PMIC_AUXADC_BIF_CONTROL_ADDRESS 0x0FA8U
#define PMIC_AUXADC_BIF_DISABLE 0x0002U
#define PMIC_AUXADC_DIE_TEMP_TRIM 0x11CEU
#define PMIC_FG_AL_SOC_ADDRESS 0x0D9AU
#define PMIC_AUXADC_TEMP_REF_TRIM 0x11D0U
#define PMIC_AUXADC_TEMP_SLOPE_TRIM 0x11D2U
#define PMIC_OTP_ROW 0x038AU
#define PMIC_OTP_READ_TRIGGER 0x039AU
#define PMIC_OTP_READ_ENABLE 0x03A0U
#define PMIC_OTP_READ_DATA 0x03A2U
#define PMIC_OTP_READ_BUSY 0x03A4U
#define PMIC_OTP_FUSE_ROW_FIRST 0x0050U
#define PMIC_OTP_FUSE_ROW_LAST 0x0056U
#define PMIC_AUXADC_READY 0x8000U
#define PMIC_AUXADC_POLL_TIMEOUT_100NS 320000U
#define PMIC_AUXADC_POLL_DELAY_US 26U
#define PMIC_OTP_POLL_TIMEOUT_100NS 300000U
#define PMIC_OTP_POLL_DELAY_US 13U
#define MTK_GAUGE_CURRENT_SENSE_INTERNAL 50U
#define MTK_GAUGE_CURRENT_TUNE_INTERNAL 1010U

typedef char PmicBrokerRequestIs64Bytes[(sizeof(MTK_PMIC_BROKER_REQUEST)==64)?1:-1];

static const GUID PmicHandlerGuid=MTK_PMIC_PRM_HANDLER_GUID;
/* A failed accepted transaction intentionally pins the PRM module for boot
   lifetime. No later caller may relock or update its outstanding journal. */
static volatile LONG PmicClientState;
/* These tokens are local capability handles, not PMIC values. They are
   committed only after the matching firmware metadata Ack and exact Unlock. */
static uint64_t PmicKeyLeaseToken;
static uint64_t PmicKeySnapshotToken;
static uint64_t PmicKeySnapshotLeaseToken;
static uint32_t PmicKeySnapshotPacked;
static MTK_GAUGE_CORE PmicBatteryGaugeCore;
static volatile LONG PmicBatteryCurrentBusy;
typedef struct {
    uint64_t LeaseToken;
    /* A failing sample can be followed by successful cleanup I/O. Keep
       the first transport error for result classification. */
    MALI_RESULT FirstFailure;
} PMIC_BATTERY_CURRENT_CONTEXT;
static PMIC_BATTERY_CURRENT_CONTEXT PmicBatteryCurrentContext;
static int PmicBatteryCurrentRead16(void *Context,uint16_t Address,uint16_t *Value);
static int PmicBatteryCurrentWrite16(void *Context,uint16_t Address,uint16_t Value);
static volatile LONG PmicBatteryBifRestoreFault;
static volatile LONG PmicBatteryTrimRestoreFault;
static MTK_GAUGE_VOLTAGE_TRIM PmicBatteryVoltageTrim;
/*
 * Busy boundary trace. Diagnostic only: plain counters without a lock, so a
 * torn count is possible and harmless. Nothing here changes a decision.
 * An event is one Busy answer seen at a boundary, retried ones included.
 */
static MTK_PMIC_BUSY_TRACE PmicBusyTrace;
static void PmicBusyBump(uint32_t *Counter) {
    if(*Counter!=0xffffffffU)++*Counter;
}
static uint8_t PmicBusyPhaseOf(uint32_t Operation) {
    switch(Operation) {
    case MtkPmicBrokerQuery:return MtkPmicBusyPhaseQuery;
    case MtkPmicBrokerAcquireKeyLease:
    case MtkPmicBrokerAcquireSdPower:
    case MtkPmicBrokerAcquireConnRails:
    case MtkPmicBrokerAcquireGaugeLease:
    case MtkPmicBrokerAcquireAudioLease:return MtkPmicBusyPhaseAcquire;
    case MtkPmicBrokerAck:
    case MtkPmicBrokerAckKeySnapshot:return MtkPmicBusyPhaseAck;
    case MtkPmicBrokerReleaseKeyLease:
    case MtkPmicBrokerReleaseSdPower:
    case MtkPmicBrokerReleaseConnRails:
    case MtkPmicBrokerReleaseGaugeLease:
    case MtkPmicBrokerReleaseAudioLease:return MtkPmicBusyPhaseRelease;
    default:return MtkPmicBusyPhaseOperation;
    }
}
static void PmicBusyNote(uint8_t Source,uint8_t Phase,uint8_t Operation,uint8_t Wire,uint32_t Detail) {
    MTK_PMIC_BUSY_EVENT Event;
    Event.Source=Source;Event.Phase=Phase;Event.Operation=Operation;Event.Wire=Wire;Event.Detail=Detail;
    if(PmicBusyTrace.Total==0U)PmicBusyTrace.First=Event;
    PmicBusyTrace.Last=Event;
    PmicBusyBump(&PmicBusyTrace.Total);
    if(Source<MtkPmicBusySourceCount)PmicBusyBump(&PmicBusyTrace.BySource[Source]);
    if(Phase<MtkPmicBusyPhaseCount)PmicBusyBump(&PmicBusyTrace.ByPhase[Phase]);
}
static void PmicBusyNoteLock(NTSTATUS Status,BOOLEAN Busy) {
    if(Status==STATUS_SUCCESS) {PmicBusyBump(&PmicBusyTrace.LockOk);return;}
    PmicBusyBump(&PmicBusyTrace.LockRefused);
    PmicBusyTrace.LastLockStatus=(uint32_t)Status;
    if(Busy)PmicBusyNote(MtkPmicBusySourcePrm,MtkPmicBusyPhaseLock,0xffU,0xffU,(uint32_t)Status);
}
static void PmicBusyNoteUnlock(NTSTATUS Status,BOOLEAN Busy) {
    if(Status==STATUS_SUCCESS) {PmicBusyBump(&PmicBusyTrace.UnlockOk);return;}
    PmicBusyBump(&PmicBusyTrace.UnlockRefused);
    PmicBusyTrace.LastUnlockStatus=(uint32_t)Status;
    if(Busy)PmicBusyNote(MtkPmicBusySourcePrm,MtkPmicBusyPhaseUnlock,0xffU,0xffU,(uint32_t)Status);
}
/* The handler did not run. Busy means prm.sys refused the call itself. */
static NTSTATUS PmicBusyInvokeStatus(uint32_t Operation,NTSTATUS Status,BOOLEAN Busy) {
    if(Busy) {
        PmicBusyNote(MtkPmicBusySourcePrm,PmicBusyPhaseOf(Operation),(uint8_t)Operation,0xffU,(uint32_t)Status);
        return STATUS_DEVICE_BUSY;
    }
    PmicBusyBump(&PmicBusyTrace.InvokeNotRun);
    PmicBusyTrace.LastInvokeStatus=(uint32_t)Status;
    return STATUS_DEVICE_NOT_READY;
}
static void PmicBusyNoteWire(uint32_t Operation,uint32_t State,uint32_t Result,uint32_t Detail) {
    PmicBusyNote(MtkPmicBusySourceWire,PmicBusyPhaseOf(Operation),(uint8_t)Operation,
        (uint8_t)(((State&0xfU)<<4)|(Result&0xfU)),Detail);
}
/* A Busy reply from the firmware broker. Detail 1: its echoed fields changed. */
static NTSTATUS PmicBusyWireStatus(uint32_t Operation,const MTK_PMIC_BROKER_REQUEST *Request,BOOLEAN Unchanged) {
    PmicBusyNoteWire(Operation,(uint32_t)Request->State,(uint32_t)Request->Result,Unchanged?0U:1U);
    return Unchanged?STATUS_DEVICE_BUSY:STATUS_DATA_ERROR;
}
static MALI_RESULT PmicBusyLocal(uint8_t Source,uint32_t Site) {
    PmicBusyNote(Source,MtkPmicBusyPhaseNone,0xffU,0xffU,Site);
    return MaliBusy;
}
static MALI_RESULT PmicBusyFromResult(uint32_t Result) {
    PmicBusyNote(MtkPmicBusySourceWireResult,MtkPmicBusyPhaseOperation,0xffU,
        (uint8_t)(0xf0U|(Result&0xfU)),0U);
    return MaliBusy;
}
static MALI_RESULT PmicBusyRegister(uint32_t Site,uint16_t Value) {
    PmicBusyNote(MtkPmicBusySourceRegister,MtkPmicBusyPhaseNone,0xffU,0xffU,(Site<<16)|Value);
    return MaliBusy;
}
static BOOLEAN PmicBatteryVoltageTrimValid;

static NTSTATUS PmicPrmExact(NTSTATUS Status) {
    return Status==STATUS_SUCCESS?STATUS_SUCCESS:(NT_SUCCESS(Status)?STATUS_UNSUCCESSFUL:Status);
}

/* Two PRM statuses say a call did not run. The kernel returns
   STATUS_PRM_INTERFACE_INACCESSIBLE until it opens the PRM interface, once,
   after IoInitSystem, which waits for every START: a START path cannot wait
   for it. prm.sys returns STATUS_PRM_CONCURRENT_OPERATION when another caller
   is inside the module (it tries the module lock once, at DISPATCH_LEVEL).
   Neither pins the journal or quarantines the client: the first is
   MaliOffline; the second is asked again after 1 ms at PASSIVE_LEVEL for up
   to 50 ms, then MaliBusy, and inside a broker job it is a wire Busy. An
   unlock that did not run keeps the module lock for the next operation
   (PmicPrmLockKept), which uses it instead of locking again. Operations are
   serialized by PmicClientState and run at PASSIVE_LEVEL, the only IRQL for
   ExGetPrmInterface (bugcheck 0x121 elsewhere). */
static BOOLEAN PmicPrmLockKept;
static BOOLEAN PmicPrmIsBusy(NTSTATUS Status) {
    return Status==STATUS_PRM_CONCURRENT_OPERATION || Status==STATUS_PRM_MODULE_ALREADY_LOCKED;
}
static BOOLEAN PmicPrmNotRun(NTSTATUS Status) {
    return Status==STATUS_PRM_INTERFACE_INACCESSIBLE || PmicPrmIsBusy(Status);
}
/* TRUE after a 1 ms pause, up to the retry budget measured from *Since. */
static BOOLEAN PmicPrmRetryPause(ULONGLONG *Since) {
    LARGE_INTEGER Delay;
    ULONGLONG Now;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return FALSE;
    Now=PmicNow();
    if(*Since==MAXULONGLONG)*Since=Now;
    if(Now<*Since || Now-*Since>=PMIC_PRM_CONTENDED_LIMIT_100NS)return FALSE;
    Delay.QuadPart=-PMIC_PRM_CONTENDED_PAUSE_100NS;
    return KeDelayExecutionThread(KernelMode,FALSE,&Delay)==STATUS_SUCCESS;
}
static BOOLEAN PmicPrmContended(NTSTATUS Status,ULONGLONG *Since) {
    return PmicPrmIsBusy(Status) && PmicPrmRetryPause(Since);
}
static NTSTATUS PmicPrmSession(NTSTATUS Status) {
    return PmicPrmNotRun(Status)?Status:PmicPrmExact(Status);
}
static NTSTATUS PmicPrmGet(PRM_INTERFACE *Interface) {
    RtlZeroMemory(Interface,sizeof(*Interface));
    return PmicPrmSession(ExGetPrmInterface(PRM_INTERFACE_V1,Interface));
}
static NTSTATUS PmicPrmLock(PRM_INTERFACE *Interface) {
    ULONGLONG Since=MAXULONGLONG;
    NTSTATUS Status;
    do Status=Interface->LockModule((GUID *)&PmicHandlerGuid); while(PmicPrmContended(Status,&Since));
    PmicBusyNoteLock(Status,PmicPrmIsBusy(Status));
    return PmicPrmSession(Status);
}
static NTSTATUS PmicPrmUnlock(PRM_INTERFACE *Interface) {
    ULONGLONG Since=MAXULONGLONG;
    NTSTATUS Status;
    do Status=Interface->UnlockModule((GUID *)&PmicHandlerGuid); while(PmicPrmContended(Status,&Since));
    /* Inaccessible is an explicit not-run, not an ambiguous result. Refresh
       the interface once and retry only the release, never the PMIC job. */
    if(Status==STATUS_PRM_INTERFACE_INACCESSIBLE && KeGetCurrentIrql()==PASSIVE_LEVEL) {
        PRM_INTERFACE Fresh;
        if(PmicPrmGet(&Fresh)==STATUS_SUCCESS && Fresh.Version==PRM_INTERFACE_V1 &&
           Fresh.UnlockModule) {
            Status=Fresh.UnlockModule((GUID *)&PmicHandlerGuid);
        }
    }
    PmicBusyNoteUnlock(Status,PmicPrmIsBusy(Status));
    Status=PmicPrmSession(Status);
    PmicPrmLockKept=PmicPrmNotRun(Status);
    return Status;
}
static NTSTATUS PmicPrmQuery(PRM_INTERFACE *Interface,BOOLEAN *Found) {
    ULONGLONG Since=MAXULONGLONG;
    NTSTATUS Status;
    do Status=Interface->QueryHandler((GUID *)&PmicHandlerGuid,Found); while(PmicPrmContended(Status,&Since));
    return PmicPrmSession(Status);
}
static BOOLEAN PmicBrokerReadable(uint32_t Address) {
    return Address==0x28U || Address==0x1508U || Address==0x1520U || Address==0x1526U ||
           Address==0x1BC8U || Address==0x1BE2U || Address==0x1BE4U || Address==0x1BF4U;
}
static BOOLEAN PmicBrokerWritable(uint32_t Address) {
    return Address==0x1508U || Address==0x1526U || Address==0x1BC8U || Address==0x1BF4U;
}
static MALI_RESULT PmicPrmStatus(NTSTATUS Status) {
    if(PmicPrmIsBusy(Status))return MaliBusy;
    if(Status==STATUS_PRM_INTERFACE_INACCESSIBLE)return MaliOffline;
    if(Status==STATUS_DEVICE_BUSY || Status==STATUS_RETRY)return MaliBusy;
    if(Status==STATUS_NOT_SUPPORTED || Status==STATUS_NOT_FOUND)return MaliUnsupported;
    if(Status==STATUS_DEVICE_NOT_READY || Status==STATUS_DELETE_PENDING)return MaliOffline;
    return MaliFault;
}
static MALI_RESULT PmicBrokerResult(uint32_t Result) {
    switch(Result) {
    case MtkPmicBrokerResultSuccess:return MaliOk;
    case MtkPmicBrokerResultInProgress:return PmicBusyFromResult(Result);
    case MtkPmicBrokerResultInvalid:return MaliInvalid;
    case MtkPmicBrokerResultBusy:return PmicBusyFromResult(Result);
    case MtkPmicBrokerResultWrongState:return MaliFault;
    case MtkPmicBrokerResultIoError:return MaliFault;
    case MtkPmicBrokerResultTimeout:return MaliTimeout;
    case MtkPmicBrokerResultStaleGeneration:return MaliFault;
    case MtkPmicBrokerResultExhausted:return MaliFault;
    default:return MaliFault;
    }
}

/* The PRM module lock pins the persistent journal across the whole transfer.
   An invocation that did not run leaves *Invoked FALSE and returns
   STATUS_DEVICE_NOT_READY (interface closed) or STATUS_DEVICE_BUSY (another
   caller in the module), the request as given. MayPause, for a call outside
   a broker job, first asks again after 1 ms pauses (PmicPrmContended). */
static NTSTATUS PmicPrmInvokeLocked(PRM_INTERFACE *Interface,
                                     MTK_PMIC_BROKER_REQUEST *Request,
                                     BOOLEAN *Invoked,BOOLEAN MayPause) {
    MTK_PMIC_BROKER_REQUEST Input=*Request;
    ULONGLONG Since=MAXULONGLONG;
    ULONG64 EfiStatus=MAXULONGLONG;
    NTSTATUS Status;
    *Invoked=FALSE;
    for(;;) {
        Status=Interface->InvokeHandler((GUID *)&PmicHandlerGuid,Request,0,&EfiStatus);
        if(!MayPause || !PmicPrmContended(Status,&Since))break;
        *Request=Input;
        EfiStatus=MAXULONGLONG;
    }
    if(PmicPrmNotRun(Status)) {
        *Request=Input;
        return PmicBusyInvokeStatus(Input.Operation,Status,PmicPrmIsBusy(Status));
    }
    Status=PmicPrmExact(Status);
    *Invoked=TRUE;
    /* A failed Invoke status is ambiguous: the handler may already have
       accepted the request. Keep it distinct from a validated wire Busy. */
    if(Status!=STATUS_SUCCESS)return STATUS_UNSUCCESSFUL;
    return EfiStatus==0?STATUS_SUCCESS:STATUS_UNSUCCESSFUL;
}
static BOOLEAN PmicWireBaseValid(const MTK_PMIC_BROKER_REQUEST *Request,
                                 uint16_t Operation,uint32_t Flags) {
    return Request->Size==sizeof(*Request) && Request->Version==MTK_PMIC_BROKER_VERSION &&
        Request->Operation==Operation && Request->Flags==Flags && Request->Reserved0==0 &&
        Request->Reserved[0]==0 && Request->Reserved[1]==0 && Request->Reserved[2]==0;
}
static BOOLEAN PmicBusyUnchanged(const MTK_PMIC_BROKER_REQUEST *Request,
                                  uint16_t Operation,uint64_t Generation,
                                  uint32_t Address,uint32_t Value) {
    return PmicWireBaseValid(Request,Operation,0) && Request->State==0 &&
        Request->Generation==Generation && Request->Result==MtkPmicBrokerResultBusy &&
        Request->Address==Address && Request->Value==Value;
}
static NTSTATUS PmicPrmCall(PRM_INTERFACE *Interface,
                            MTK_PMIC_BROKER_REQUEST *Request,
                            uint16_t Operation,uint64_t Generation,
                            uint32_t Address,uint32_t Value,
                            BOOLEAN *Invoked) {
    NTSTATUS Status=PmicPrmInvokeLocked(Interface,Request,Invoked,FALSE);
    if(Status!=STATUS_SUCCESS)return Status;
    if(!PmicWireBaseValid(Request,Operation,0))return STATUS_DATA_ERROR;
    if(Request->Result==MtkPmicBrokerResultBusy)
        return PmicBusyWireStatus(Operation,Request,PmicBusyUnchanged(Request,Operation,Generation,Address,Value));
    if(Request->Reserved0 || Request->State>MtkPmicBrokerStateFault ||
       Request->Result>MtkPmicBrokerResultExhausted)return STATUS_DATA_ERROR;
    return STATUS_SUCCESS;
}
/* Asks the firmware to re-arm the deadline of the unfinished job this
 * driver owns. Nothing is replayed: the job continues from its journal on
 * the next Step. Firmware without this operation answers Invalid, which
 * keeps the previous behaviour. */
static BOOLEAN PmicPrmResume(PRM_INTERFACE *Interface,uint64_t Generation)
{
    MTK_PMIC_BROKER_REQUEST Request;
    BOOLEAN Invoked=FALSE;
    NTSTATUS Status;

    RtlZeroMemory(&Request,sizeof(Request));
    Request.Size=sizeof(Request);Request.Version=MTK_PMIC_BROKER_VERSION;
    Request.Operation=MtkPmicBrokerResume;Request.Generation=Generation;
    Status=PmicPrmCall(Interface,&Request,MtkPmicBrokerResume,Generation,0,0,&Invoked);
    return (BOOLEAN)(Status==STATUS_SUCCESS &&
                     Request.Result==MtkPmicBrokerResultInProgress &&
                     Request.State==MtkPmicBrokerStatePending &&
                     Request.Generation==Generation);
}

static MALI_RESULT PmicBrokerTransaction(uint32_t Operation,uint32_t Address,
                                         uint16_t WriteValue,uint16_t *ReadValue,
                                         MTK_PMIC_KEY_SNAPSHOT *KeySnapshot) {
    PRM_INTERFACE Interface;
    MTK_PMIC_BROKER_REQUEST Request;
    ULONGLONG Started;
    uint64_t Generation=0;
    uint32_t Polls,Resumes=0;
    BOOLEAN IsRead=Operation==MtkPmicBrokerBeginRead;
    BOOLEAN IsWrite=Operation==MtkPmicBrokerBeginWrite;
    BOOLEAN IsKeySnapshot=Operation==MtkPmicBrokerBeginKeySnapshot;
    BOOLEAN Found=FALSE,Locked=FALSE,Invoked=FALSE,Done=FALSE,JournalPinned=FALSE,Quarantined=FALSE;
    NTSTATUS Status,UnlockStatus=STATUS_SUCCESS;
    MALI_RESULT Result=MaliFault;
    MALI_RESULT OperationResult=MaliFault;
    LONG ClientState;
    uint16_t BeginOperation=(uint16_t)Operation;
    uint32_t ExpectedValue=IsWrite?WriteValue:0;
    uint32_t BeginAddress=IsKeySnapshot?0:Address;
    uint32_t ResponseAddress=IsKeySnapshot?PMIC_KEY_STATUS_ADDRESS:Address;
    uint32_t FinalValue=0;

    if(KeGetCurrentIrql()!=PASSIVE_LEVEL ||
       (IsRead && (!PmicBrokerReadable(Address) || !ReadValue || WriteValue)) ||
       (IsWrite && (!PmicBrokerReadable(Address) || !PmicBrokerWritable(Address))) ||
       (IsKeySnapshot && (!KeySnapshot || Address || WriteValue)) ||
       (!IsRead && !IsWrite && !IsKeySnapshot))return MaliInvalid;
    ClientState=InterlockedCompareExchange(&PmicClientState,1,0);
    if(ClientState!=0)return ClientState==2?MaliFault:PmicBusyLocal(MtkPmicBusySourceLocalClient,1U);
    Status=PmicPrmGet(&Interface);
    if(Status!=STATUS_SUCCESS) {Result=PmicPrmStatus(Status);goto Exit;}
    if(Interface.Version!=PRM_INTERFACE_V1 || !Interface.LockModule || !Interface.UnlockModule ||
       !Interface.QueryHandler || !Interface.InvokeHandler) {Result=MaliUnsupported;goto Exit;}
    if(!PmicPrmLockKept) {
        Status=PmicPrmLock(&Interface);
        if(Status!=STATUS_SUCCESS) {Result=PmicPrmStatus(Status);goto Exit;}
    }
    Locked=TRUE;
    Status=PmicPrmQuery(&Interface,&Found);
    if(Status!=STATUS_SUCCESS || !Found) {
        Result=Status==STATUS_SUCCESS?MaliUnsupported:PmicPrmStatus(Status);
        goto Exit;
    }

    Started=PmicNow();
    for(Polls=0;Polls<PMIC_PRM_MAX_POLLS;Polls++) {
        RtlZeroMemory(&Request,sizeof(Request));
        Request.Size=sizeof(Request);Request.Version=MTK_PMIC_BROKER_VERSION;
        Request.Operation=BeginOperation;Request.Address=BeginAddress;Request.Value=ExpectedValue;
        Status=PmicPrmCall(&Interface,&Request,BeginOperation,0,BeginAddress,ExpectedValue,&Invoked);
        if(Status==STATUS_DEVICE_BUSY) {
            if(PmicNow()-Started>=PMIC_PRM_TIMEOUT_100NS) {Result=MaliBusy;goto Exit;}
            KeStallExecutionProcessor(PMIC_PRM_POLL_DELAY_US);continue;
        }
        /* A v1 broker predating opcode 5 rejects the new operation without
           accepting it. Its idle cache fields may describe the last transfer,
           so recognize only a structurally valid Invalid+Idle rejection. */
        if(IsKeySnapshot && Status==STATUS_SUCCESS &&
           Request.Result==MtkPmicBrokerResultInvalid &&
           Request.State==MtkPmicBrokerStateIdle) {
            Result=MaliUnsupported;goto Exit;
        }
        if(Invoked)JournalPinned=TRUE;
        if(Status!=STATUS_SUCCESS) {Result=Invoked?MaliFault:PmicPrmStatus(Status);goto Exit;}
        if(Request.Result!=MtkPmicBrokerResultInProgress ||
           Request.State!=MtkPmicBrokerStatePending || !Request.Generation ||
           Request.Address!=ResponseAddress ||
           Request.Value!=(IsKeySnapshot?0:ExpectedValue)) {Result=MaliFault;goto Exit;}
        Generation=Request.Generation;
        Polls=0;
        break;
    }
    if(!Generation) {Result=MaliBusy;goto Exit;}

StepAgain:
    for(;Polls<PMIC_PRM_MAX_POLLS;Polls++) {
        RtlZeroMemory(&Request,sizeof(Request));
        Request.Size=sizeof(Request);Request.Version=MTK_PMIC_BROKER_VERSION;
        Request.Operation=MtkPmicBrokerStep;Request.Generation=Generation;
        Status=PmicPrmCall(&Interface,&Request,MtkPmicBrokerStep,Generation,0,0,&Invoked);
        if(Status==STATUS_DEVICE_BUSY) {
            if(PmicNow()-Started>=PMIC_PRM_TIMEOUT_100NS)goto StepExpired;
            KeStallExecutionProcessor(PMIC_PRM_POLL_DELAY_US);continue;
        }
        if(Status!=STATUS_SUCCESS) {Result=MaliFault;goto Exit;}
        if(Request.State==MtkPmicBrokerStateFault) {
            /* A deadline fault of the job this driver owns can be resumed. */
            if(Request.Result==MtkPmicBrokerResultTimeout && Request.Generation==Generation &&
               Resumes<PMIC_PRM_MAX_RESUMES && PmicPrmResume(&Interface,Generation)) {
                Resumes++;Started=PmicNow();Polls=0;goto StepAgain;
            }
            Result=MaliFault;goto Exit;
        }
        if(Request.Generation!=Generation || Request.Address!=ResponseAddress ||
           (IsWrite && Request.Value!=ExpectedValue)) {Result=MaliFault;goto Exit;}
        if(Request.Result==MtkPmicBrokerResultInProgress && Request.State==MtkPmicBrokerStatePending) {
            if(((IsRead || IsKeySnapshot) && Request.Value!=0) ||
               (IsWrite && Request.Value!=ExpectedValue)) {Result=MaliFault;goto Exit;}
            if(PmicNow()-Started>=PMIC_PRM_TIMEOUT_100NS)goto StepExpired;
            KeStallExecutionProcessor(PMIC_PRM_POLL_DELAY_US);continue;
        }
        if(Request.State!=MtkPmicBrokerStateDone) {Result=MaliFault;goto Exit;}
        if(IsKeySnapshot && Request.Result!=MtkPmicBrokerResultSuccess) {Result=MaliFault;goto Exit;}
        if(Request.Result!=MtkPmicBrokerResultSuccess && Request.Result!=MtkPmicBrokerResultInvalid) {
            Result=MaliFault;goto Exit;
        }
        Result=PmicBrokerResult(Request.Result);
        if(Result==MaliOk) {
            if(IsRead) {
                if(Request.Value>UINT16_MAX) {Result=MaliFault;goto Exit;}
                FinalValue=Request.Value;
            } else if(IsWrite) {
                if(Request.Value!=ExpectedValue) {Result=MaliFault;goto Exit;}
            } else {
                FinalValue=Request.Value;
            }
        } else if((IsRead || IsKeySnapshot) && Request.Value!=0) {
            Result=MaliFault;goto Exit;
        }
        Done=TRUE;break;
    }
    if(Done)goto StepDone;
StepExpired:
    /* The firmware job is still unfinished. Ask the firmware to re-arm its
     * deadline and keep stepping, instead of abandoning the job and pinning
     * the PRM module for the rest of the boot. Nothing is replayed. */
    if(Resumes<PMIC_PRM_MAX_RESUMES && PmicPrmResume(&Interface,Generation)) {
        Resumes++;Started=PmicNow();Polls=0;goto StepAgain;
    }
    Result=MaliTimeout;goto Exit;
StepDone:
    OperationResult=Result;

    for(Polls=0;Polls<PMIC_PRM_MAX_POLLS;Polls++) {
        RtlZeroMemory(&Request,sizeof(Request));
        Request.Size=sizeof(Request);Request.Version=MTK_PMIC_BROKER_VERSION;
        Request.Operation=MtkPmicBrokerAck;Request.Generation=Generation;
        Status=PmicPrmCall(&Interface,&Request,MtkPmicBrokerAck,Generation,0,0,&Invoked);
        if(Status==STATUS_DEVICE_BUSY) {
            if(PmicNow()-Started>=PMIC_PRM_TIMEOUT_100NS) {Result=MaliTimeout;goto Exit;}
            KeStallExecutionProcessor(PMIC_PRM_POLL_DELAY_US);continue;
        }
        if(Status!=STATUS_SUCCESS || Request.State!=MtkPmicBrokerStateIdle ||
           Request.Generation!=Generation || Request.Address!=ResponseAddress ||
           Request.Value!=(IsWrite?ExpectedValue:FinalValue) ||
           Request.Result!=MtkPmicBrokerResultSuccess) {Result=MaliFault;goto Exit;}
        JournalPinned=FALSE;
        Result=OperationResult==MaliInvalid?MaliFault:OperationResult;
        break;
    }
    if(Polls==PMIC_PRM_MAX_POLLS) {Result=MaliTimeout;goto Exit;}

Exit:
    if(Locked && !JournalPinned) {
        UnlockStatus=PmicPrmUnlock(&Interface);
        if(UnlockStatus!=STATUS_SUCCESS && !PmicPrmLockKept) {Result=MaliFault;Quarantined=TRUE;}
    }
    if(JournalPinned)Quarantined=TRUE;
    if(Result==MaliOk && IsRead)*ReadValue=(uint16_t)FinalValue;
    if(Result==MaliOk && IsKeySnapshot) {
        KeySnapshot->GroupStatus=(uint16_t)(FinalValue>>16);
        KeySnapshot->TopStatus=(uint16_t)FinalValue;
    }
    InterlockedExchange(&PmicClientState,Quarantined?2:0);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmRead16(uint32_t Address,uint16_t *Value) {
    if(!Value)return MaliInvalid;
    return PmicBrokerTransaction(MtkPmicBrokerBeginRead,Address,0,Value,0);
}
MALI_RESULT MtkSpmPmicPrmWrite16(uint32_t Address,uint16_t Value) {
    return PmicBrokerTransaction(MtkPmicBrokerBeginWrite,Address,Value,0,0);
}
MALI_RESULT MtkSpmPmicPrmReadKeySnapshot(MTK_PMIC_KEY_SNAPSHOT *Snapshot) {
    if(!Snapshot)return MaliInvalid;
    return PmicBrokerTransaction(MtkPmicBrokerBeginKeySnapshot,0,0,0,Snapshot);
}

static MALI_RESULT PmicKeyClientEnter(void) {
    LONG ClientState;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    ClientState=InterlockedCompareExchange(&PmicClientState,1,0);
    if(ClientState!=0)return ClientState==2?MaliFault:PmicBusyLocal(MtkPmicBusySourceLocalClient,2U);
    return MaliOk;
}
static void PmicKeyClientLeave(void) {
    /* Never erase a quarantine while releasing a successful caller lock. */
    (void)InterlockedCompareExchange(&PmicClientState,0,1);
}
static MALI_RESULT PmicKeyClientQuarantine(void) {
    InterlockedExchange(&PmicClientState,2);
    return MaliFault;
}

/* A passive teardown may drain the pin only if a previous Unlock
   explicitly did not run and no uncertain firmware job owns the journal. */
MALI_RESULT MtkSpmPmicPrmDrainKnownLock(void) {
    MALI_RESULT Result=PmicKeyClientEnter();
    PRM_INTERFACE Interface;
    NTSTATUS Status;
    if(Result!=MaliOk)return Result;
    if(!PmicPrmLockKept)goto Exit;
    Status=PmicPrmGet(&Interface);
    if(Status==STATUS_SUCCESS) {
        if(Interface.Version!=PRM_INTERFACE_V1 || !Interface.UnlockModule) {
            Result=MaliUnsupported;
            goto Exit;
        }
        Status=PmicPrmUnlock(&Interface);
        if(Status!=STATUS_SUCCESS && !PmicPrmLockKept)
            return PmicKeyClientQuarantine();
    }
    Result=PmicPrmStatus(Status);
    if(Status==STATUS_SUCCESS)Result=MaliOk;
Exit:
    PmicKeyClientLeave();
    return Result;
}

/* Open and pin the PRM handler while the caller owns PmicClientState. */
static MALI_RESULT PmicKeyOpen(PRM_INTERFACE *Interface,BOOLEAN *Locked) {
    BOOLEAN Found=FALSE;
    NTSTATUS Status;
    *Locked=FALSE;
    Status=PmicPrmGet(Interface);
    if(Status!=STATUS_SUCCESS) {
        PmicKeyClientLeave();
        return PmicPrmStatus(Status);
    }
    if(Interface->Version!=PRM_INTERFACE_V1 || !Interface->LockModule ||
       !Interface->UnlockModule || !Interface->QueryHandler || !Interface->InvokeHandler) {
        PmicKeyClientLeave();
        return MaliUnsupported;
    }
    if(!PmicPrmLockKept) {
        Status=PmicPrmLock(Interface);
        if(Status!=STATUS_SUCCESS) {
            PmicKeyClientLeave();
            return PmicPrmStatus(Status);
        }
    }
    *Locked=TRUE;
    Status=PmicPrmQuery(Interface,&Found);
    if(Status!=STATUS_SUCCESS || !Found) {
        MALI_RESULT Result=Status==STATUS_SUCCESS?MaliUnsupported:PmicPrmStatus(Status);
        NTSTATUS Unlock=PmicPrmUnlock(Interface);
        if(Unlock!=STATUS_SUCCESS && !PmicPrmLockKept)return PmicKeyClientQuarantine();
        *Locked=FALSE;
        PmicKeyClientLeave();
        return Result;
    }
    return MaliOk;
}

/* Unlock only after every accepted firmware job has been metadata-acked.
   Any uncertain accepted job or failed unlock permanently quarantines the
   module lease, matching the v1 transaction policy. */
static MALI_RESULT PmicKeyClose(PRM_INTERFACE *Interface,BOOLEAN *Locked,
                                BOOLEAN Pinned,MALI_RESULT Result) {
    if(*Locked && !Pinned) {
        NTSTATUS Status=PmicPrmUnlock(Interface);
        if(Status!=STATUS_SUCCESS && !PmicPrmLockKept)Pinned=TRUE;
        else *Locked=FALSE;
    }
    if(Pinned) {
        (void)PmicKeyClientQuarantine();
        /* Preserve the bounded accepted-job timeout for the caller, as v1
           does, while keeping the client and firmware journal quarantined. */
        return Result==MaliTimeout?MaliTimeout:MaliFault;
    }
    /* The caller publishes its retained tokens before dropping client CAS. */
    return Result;
}

static BOOLEAN PmicV2HeaderValid(const MTK_PMIC_BROKER_REQUEST *Request,
                                 uint16_t Version,uint16_t Operation,uint32_t Flags) {
    return Request->Size==sizeof(*Request) &&
        Request->Version==Version &&
        Request->Operation==Operation && Request->Flags==Flags &&
        Request->Reserved0==0 && Request->Reserved[0]==0 &&
        Request->Reserved[1]==0 && Request->Reserved[2]==0;
}
static BOOLEAN PmicV2BusyUnchanged(const MTK_PMIC_BROKER_REQUEST *Request,
                                    uint16_t Version,uint16_t Operation,uint64_t Generation,
                                    uint32_t Address,uint32_t Value) {
    return PmicV2HeaderValid(Request,Version,Operation,0) &&
        Request->State==MtkPmicBrokerStateIdle &&
        Request->Generation==Generation &&
        Request->Result==MtkPmicBrokerResultBusy &&
        Request->Address==Address && Request->Value==Value;
}
static NTSTATUS PmicV2Call(PRM_INTERFACE *Interface,
                           MTK_PMIC_BROKER_REQUEST *Request,
                           uint16_t Version,uint16_t Operation,uint64_t Generation,
                           uint32_t Address,uint32_t Value,
                           BOOLEAN *Invoked) {
    NTSTATUS Status=PmicPrmInvokeLocked(Interface,Request,Invoked,FALSE);
    if(Status!=STATUS_SUCCESS)return *Invoked?STATUS_UNSUCCESSFUL:Status;
    if(!PmicV2HeaderValid(Request,Version,Operation,0) ||
       Request->State>MtkPmicBrokerStateFault ||
       Request->Result>MtkPmicBrokerResultSiblingPending)
        return STATUS_DATA_ERROR;
    if(Request->Result==MtkPmicBrokerResultBusy)
        return PmicBusyWireStatus(Operation,Request,PmicV2BusyUnchanged(Request,Version,Operation,Generation,Address,Value));
    return STATUS_SUCCESS;
}
static MALI_RESULT PmicV2Rejected(uint32_t Result) {
    switch(Result) {
    case MtkPmicBrokerResultInvalid:
    case MtkPmicBrokerResultWrongState:
    case MtkPmicBrokerResultStaleGeneration:
        return MaliInvalid;
    case MtkPmicBrokerResultExhausted:
        return MaliFault;
    default:
        return MaliFault;
    }
}
static void PmicKeyStall(void) {
    KeStallExecutionProcessor(PMIC_PRM_POLL_DELAY_US);
}
static BOOLEAN PmicKeyTimedOut(ULONGLONG Started,uint32_t Polls) {
    ULONGLONG Now=PmicNow();
    return Polls>=PMIC_PRM_MAX_POLLS || Now<Started ||
        Now-Started>=PMIC_PRM_TIMEOUT_100NS;
}

/* v2 Query is deliberately no-MMIO. A well-formed Invalid+Idle response is
   the only accepted compatibility signal from a pre-v2 firmware broker; its
   cached address/value/generation are not treated as query results. */
static MALI_RESULT PmicV2QueryLocked(PRM_INTERFACE *Interface,uint16_t Version,
                                      uint32_t ExpectedFlags,BOOLEAN *Pinned) {
    MTK_PMIC_BROKER_REQUEST Request;
    BOOLEAN Invoked=FALSE;
    NTSTATUS Status;
    RtlZeroMemory(&Request,sizeof(Request));
    Request.Size=sizeof(Request);
    Request.Version=Version;
    Request.Operation=MtkPmicBrokerQuery;
    Status=PmicPrmInvokeLocked(Interface,&Request,&Invoked,TRUE);
    if(Status!=STATUS_SUCCESS) {
        if(!Invoked)return PmicPrmStatus(Status);
        *Pinned=TRUE;
        return MaliFault;
    }
    if(Request.Result==MtkPmicBrokerResultInvalid &&
       PmicV2HeaderValid(&Request,Version,MtkPmicBrokerQuery,0) &&
       Request.State==MtkPmicBrokerStateIdle)
        return MaliUnsupported;
    if(Request.Result==MtkPmicBrokerResultBusy) {
        PmicBusyNoteWire(MtkPmicBrokerQuery,Request.State,Request.Result,0U);
        if(PmicV2BusyUnchanged(&Request,Version,MtkPmicBrokerQuery,0,0,0))
            return MaliBusy;
        *Pinned=TRUE;
        return MaliFault;
    }
    if(!PmicV2HeaderValid(&Request,Version,MtkPmicBrokerQuery,ExpectedFlags) ||
       Request.State!=MtkPmicBrokerStateIdle ||
       Request.Result!=MtkPmicBrokerResultSuccess || Request.Generation ||
       Request.Address || Request.Value) {
        *Pinned=TRUE;
        return MaliFault;
    }
    return MaliOk;
}

/* Execute one accepted v2 job. The request's caller token is used only on the
   Begin operation; Step and metadata Ack use the fresh job generation. */
static MALI_RESULT PmicV2RunJobLocked(
    PRM_INTERFACE *Interface,uint16_t Version,uint16_t Operation,uint64_t InputToken,
    uint32_t ResponseAddress,uint32_t AcceptedValue,uint32_t FixedFinalValue,
    BOOLEAN FinalValueIsInput,BOOLEAN *Pinned,uint64_t *JobGeneration,
    uint32_t *FinalValue,uint32_t *FinalResult) {
    MTK_PMIC_BROKER_REQUEST Request;
    ULONGLONG Started=PmicNow();
    BOOLEAN Invoked=FALSE,Accepted=FALSE,Done=FALSE;
    uint64_t Generation=0;
    uint32_t ResultValue=0,TerminalResult=MtkPmicBrokerResultSuccess;
    NTSTATUS Status;
    uint32_t Polls;

    for(Polls=0;Polls<PMIC_PRM_MAX_POLLS;Polls++) {
        RtlZeroMemory(&Request,sizeof(Request));
        Request.Size=sizeof(Request);
        Request.Version=Version;
        Request.Operation=Operation;
        Request.Generation=InputToken;
        if((Version==MTK_PMIC_BROKER_VERSION_GAUGE || Version==MTK_PMIC_BROKER_VERSION_ACCDET ||
            Version==MTK_PMIC_BROKER_VERSION_ACCDET_TRIM ||
            Version==MTK_PMIC_BROKER_VERSION_ACCDET_STATE ||
            Version==MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG) &&
           (Operation==MtkPmicBrokerBeginGaugeRead ||
            Operation==MtkPmicBrokerBeginGaugeWrite)) {
            Request.Address=ResponseAddress;
            Request.Value=AcceptedValue;
        }
        Status=PmicV2Call(Interface,&Request,Version,Operation,InputToken,
            Request.Address,Request.Value,&Invoked);
        if(Status==STATUS_DEVICE_BUSY) {
            if(PmicKeyTimedOut(Started,Polls))return MaliBusy;
            PmicKeyStall();
            continue;
        }
        if(Status!=STATUS_SUCCESS) {
            *Pinned=Invoked;
            return Invoked?MaliFault:PmicPrmStatus(Status);
        }
        if(Request.Result==MtkPmicBrokerResultInvalid ||
           Request.Result==MtkPmicBrokerResultWrongState ||
           Request.Result==MtkPmicBrokerResultStaleGeneration ||
           Request.Result==MtkPmicBrokerResultExhausted) {
            if(Request.State!=MtkPmicBrokerStateIdle) {
                *Pinned=TRUE;
                return MaliFault;
            }
            return PmicV2Rejected(Request.Result);
        }
        /* A fully borrowed enable mask can release without PMIC I/O. It
           still owns a fresh terminal job until its metadata Ack succeeds. */
        if((Operation==MtkPmicBrokerReleaseKeyLease ||
            Operation==MtkPmicBrokerAcquireGaugeLease) &&
           Request.Result==MtkPmicBrokerResultSuccess &&
           Request.State==MtkPmicBrokerStateDone && Request.Generation>InputToken &&
           Request.Address==ResponseAddress && Request.Value==FixedFinalValue) {
            Generation=Request.Generation;
            Accepted=TRUE;Done=TRUE;*Pinned=TRUE;
            ResultValue=Request.Value;
            TerminalResult=Request.Result;
            break;
        }
        if(Request.Result!=MtkPmicBrokerResultInProgress ||
           Request.State!=MtkPmicBrokerStatePending ||
           !Request.Generation || Request.Generation<=InputToken ||
           Request.Address!=ResponseAddress || Request.Value!=AcceptedValue) {
            *Pinned=TRUE;
            return MaliFault;
        }
        Generation=Request.Generation;
        Accepted=TRUE;
        *Pinned=TRUE;
        break;
    }
    if(!Accepted)return MaliBusy;

    for(Polls=0;!Done && Polls<PMIC_PRM_MAX_POLLS;Polls++) {
        RtlZeroMemory(&Request,sizeof(Request));
        Request.Size=sizeof(Request);
        Request.Version=Version;
        Request.Operation=MtkPmicBrokerStep;
        Request.Generation=Generation;
        Status=PmicV2Call(Interface,&Request,Version,MtkPmicBrokerStep,Generation,0,0,&Invoked);
        if(Status==STATUS_DEVICE_BUSY) {
            if(PmicKeyTimedOut(Started,Polls))return MaliTimeout;
            PmicKeyStall();
            continue;
        }
        if(Status!=STATUS_SUCCESS) {
            *Pinned=TRUE;
            return MaliFault;
        }
        if(Request.State==MtkPmicBrokerStateFault) {
            *Pinned=TRUE;
            return PmicBrokerResult(Request.Result);
        }
        if(Request.State==MtkPmicBrokerStatePending &&
           Request.Result==MtkPmicBrokerResultInProgress) {
            if(Request.Generation!=Generation ||
               Request.Address!=ResponseAddress ||
               Request.Value!=AcceptedValue) {
                *Pinned=TRUE;
                return MaliFault;
            }
            if(PmicKeyTimedOut(Started,Polls))return MaliTimeout;
            PmicKeyStall();
            continue;
        }
        if(Request.State!=MtkPmicBrokerStateDone ||
           (Request.Result!=MtkPmicBrokerResultSuccess &&
            !(Operation==MtkPmicBrokerAckKeySnapshot &&
              Request.Result==MtkPmicBrokerResultSiblingPending) &&
            !(Version==MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG &&
              Operation==MtkPmicBrokerBeginGaugeWrite &&
              (Request.Result==MtkPmicBrokerResultInvalid ||
               Request.Result==MtkPmicBrokerResultIoError))) ||
           Request.Generation!=Generation || Request.Address!=ResponseAddress ||
           (FinalValueIsInput && Request.Value!=FixedFinalValue) ||
           ((Operation==MtkPmicBrokerAcquireKeyLease ||
             Operation==MtkPmicBrokerReleaseKeyLease) &&
            Request.Value!=PMIC_KEY_IRQ_ENABLE_MASK)) {
            *Pinned=TRUE;
            return MaliFault;
        }
        ResultValue=Request.Value;
        TerminalResult=Request.Result;
        Done=TRUE;
        break;
    }
    if(!Done)return MaliTimeout;

    for(Polls=0;Polls<PMIC_PRM_MAX_POLLS;Polls++) {
        RtlZeroMemory(&Request,sizeof(Request));
        Request.Size=sizeof(Request);
        Request.Version=Version;
        Request.Operation=MtkPmicBrokerAck;
        Request.Generation=Generation;
        Status=PmicV2Call(Interface,&Request,Version,MtkPmicBrokerAck,Generation,0,0,&Invoked);
        if(Status==STATUS_DEVICE_BUSY) {
            if(PmicKeyTimedOut(Started,Polls))return MaliTimeout;
            PmicKeyStall();
            continue;
        }
        if(Status!=STATUS_SUCCESS || Request.State!=MtkPmicBrokerStateIdle ||
           Request.Generation!=Generation || Request.Address!=ResponseAddress ||
           Request.Value!=ResultValue ||
           Request.Result!=MtkPmicBrokerResultSuccess) {
            *Pinned=TRUE;
            return MaliFault;
        }
        *Pinned=FALSE;
        *JobGeneration=Generation;
        *FinalValue=ResultValue;
        *FinalResult=TerminalResult;
        return MaliOk;
    }
    return MaliTimeout;
}

MALI_RESULT MtkSpmPmicPrmQueryKeyIrq(void) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    MALI_RESULT Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,PMIC_KEY_IRQ_CAPABILITIES,&Pinned);
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    PmicKeyClientLeave();
    return Result;
}

MALI_RESULT MtkSpmPmicPrmAcquireKeyIrqLease(uint64_t *LeaseToken) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!LeaseToken)return MaliInvalid;
    Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    if(PmicKeyLeaseToken) {
        PmicKeyClientLeave();
        return MaliBusy;
    }
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,PMIC_KEY_IRQ_CAPABILITIES,&Pinned);
    if(Result!=MaliOk)goto Exit;
    Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerAcquireKeyLease,0,
            PMIC_KEY_IRQ_ENABLE_ADDRESS,PMIC_KEY_IRQ_ENABLE_MASK,
            PMIC_KEY_IRQ_ENABLE_MASK,TRUE,&Pinned,&JobGeneration,
            &FinalValue,&FinalResult);
    if(Result!=MaliOk)goto Exit;
    if(FinalResult!=MtkPmicBrokerResultSuccess ||
       FinalValue!=PMIC_KEY_IRQ_ENABLE_MASK) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    if(Result==MaliOk) {
        PmicKeyLeaseToken=JobGeneration;
        PmicKeySnapshotToken=0;
        PmicKeySnapshotLeaseToken=0;
        PmicKeySnapshotPacked=0;
        *LeaseToken=JobGeneration;
    }
    PmicKeyClientLeave();
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReleaseKeyIrqLease(uint64_t LeaseToken) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    if(!LeaseToken || LeaseToken!=PmicKeyLeaseToken) {
        PmicKeyClientLeave();
        return MaliInvalid;
    }
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,PMIC_KEY_IRQ_CAPABILITIES,&Pinned);
    if(Result!=MaliOk)goto Exit;
    Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerReleaseKeyLease,
            LeaseToken,PMIC_KEY_IRQ_ENABLE_ADDRESS,PMIC_KEY_IRQ_ENABLE_MASK,
            PMIC_KEY_IRQ_ENABLE_MASK,TRUE,&Pinned,&JobGeneration,
            &FinalValue,&FinalResult);
    if(Result!=MaliOk)goto Exit;
    if(FinalResult!=MtkPmicBrokerResultSuccess ||
       FinalValue!=PMIC_KEY_IRQ_ENABLE_MASK) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    if(Result==MaliOk) {
        PmicKeyLeaseToken=0;
        PmicKeySnapshotToken=0;
        PmicKeySnapshotLeaseToken=0;
        PmicKeySnapshotPacked=0;
    }
    PmicKeyClientLeave();
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadKeyIrqSnapshot(
    uint64_t LeaseToken,MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!Snapshot || !LeaseToken)return MaliInvalid;
    Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    if(LeaseToken!=PmicKeyLeaseToken) {
        PmicKeyClientLeave();
        return MaliInvalid;
    }
    if(PmicKeySnapshotToken) {
        PmicKeyClientLeave();
        return MaliBusy;
    }
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,PMIC_KEY_IRQ_CAPABILITIES,&Pinned);
    if(Result!=MaliOk)goto Exit;
    Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerBeginKeySnapshot,
            LeaseToken,PMIC_KEY_STATUS_ADDRESS,0,0,FALSE,
            &Pinned,&JobGeneration,&FinalValue,&FinalResult);
    if(Result!=MaliOk)goto Exit;
    if(FinalResult!=MtkPmicBrokerResultSuccess) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    if(Result==MaliOk) {
        MTK_PMIC_KEY_IRQ_SNAPSHOT Output;
        Output.Generation=JobGeneration;
        Output.GroupStatus=(uint16_t)(FinalValue>>16);
        Output.TopStatus=(uint16_t)FinalValue;
        PmicKeySnapshotToken=JobGeneration;
        PmicKeySnapshotLeaseToken=LeaseToken;
        PmicKeySnapshotPacked=FinalValue;
        *Snapshot=Output;
    }
    PmicKeyClientLeave();
    return Result;
}

MALI_RESULT MtkSpmPmicPrmAckKeyIrqSnapshot(
    const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    uint64_t JobGeneration=0;
    uint32_t Packed,FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!Snapshot || !Snapshot->Generation)return MaliInvalid;
    Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    Packed=((uint32_t)Snapshot->GroupStatus<<16)|Snapshot->TopStatus;
    if(!PmicKeyLeaseToken || !PmicKeySnapshotToken ||
       Snapshot->Generation!=PmicKeySnapshotToken ||
       PmicKeySnapshotLeaseToken!=PmicKeyLeaseToken ||
       Packed!=PmicKeySnapshotPacked) {
        PmicKeyClientLeave();
        return MaliInvalid;
    }
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,PMIC_KEY_IRQ_CAPABILITIES,&Pinned);
    if(Result!=MaliOk)goto Exit;
    Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerAckKeySnapshot,
            Snapshot->Generation,PMIC_KEY_STATUS_ADDRESS,Packed,Packed,TRUE,
            &Pinned,&JobGeneration,&FinalValue,&FinalResult);
    if(Result!=MaliOk)goto Exit;
    if(FinalValue!=Packed ||
       (FinalResult!=MtkPmicBrokerResultSuccess &&
        FinalResult!=MtkPmicBrokerResultSiblingPending)) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=FinalResult==MtkPmicBrokerResultSiblingPending?PmicBusyFromResult(FinalResult):MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    if(Result==MaliOk && FinalResult==MtkPmicBrokerResultSuccess) {
        PmicKeySnapshotToken=0;
        PmicKeySnapshotLeaseToken=0;
        PmicKeySnapshotPacked=0;
    }
    PmicKeyClientLeave();
    return Result;
}

static BOOLEAN PmicFuseRowAllowed(uint16_t Row) {
    return !(Row&1U) && ((Row>=0x40U && Row<=0x4AU) ||
        (Row>=PMIC_OTP_FUSE_ROW_FIRST && Row<=PMIC_OTP_FUSE_ROW_LAST));
}

static BOOLEAN PmicGaugeReadAddressAllowed(uint32_t Address) {
    return Address==0x0D0AU || Address==0x0D8AU || Address==0x0D9AU || Address==0x1108U ||
           Address==0x110AU || Address==0x10D4U || Address==0x10D6U || Address==0x10D8U ||
           Address==0x1088U || Address==0x108EU || Address==0x1090U ||
           Address==PMIC_AUXADC_BIF_VOLTAGE_ADDRESS ||
           Address==PMIC_AUXADC_BIF_CONTROL_ADDRESS ||
           Address==0x012AU || Address==0x010CU ||
           Address==PMIC_AUXADC_DIE_TEMP_TRIM || Address==PMIC_AUXADC_TEMP_REF_TRIM ||
           Address==PMIC_AUXADC_TEMP_SLOPE_TRIM || Address==PMIC_OTP_ROW ||
           Address==PMIC_OTP_READ_TRIGGER || Address==PMIC_OTP_READ_ENABLE ||
           Address==PMIC_OTP_READ_DATA || Address==PMIC_OTP_READ_BUSY;
}
static uint16_t PmicGaugeWriteMask(uint32_t Address,uint16_t Value) {
    if(Address==0x0D0AU && (Value==0U || Value==1U || Value==8U || Value==0x8008U))
        return 0x8009U;
    if(Address==PMIC_AUXADC_REQUEST_ADDRESS && Value!=0U &&
       (Value&~0x0819U)==0U && (Value&(Value-1U))==0U)
        return 0xFFFFU;
    if(Address==PMIC_AUXADC_BIF_CONTROL_ADDRESS)return PMIC_AUXADC_BIF_DISABLE;
    if(Address==0x110AU && (Value==0x100U || Value==0x200U || Value==0x400U))
        return 0xFFFFU;
    if(Address==PMIC_OTP_ROW && PmicFuseRowAllowed(Value))
        return 0xFFFFU;
    if((Address==PMIC_OTP_READ_TRIGGER || Address==PMIC_OTP_READ_ENABLE) && Value<=1U)
        return 0xFFFFU;
    if((Address==0x012CU || Address==0x012EU) && Value==0x0004U)
        return 0x0004U;
    if((Address==0x010EU || Address==0x0110U) && Value==0x0010U)
        return 0x0010U;
    return 0U;
}
static BOOLEAN PmicGaugeWriteAllowed(uint32_t Address,uint16_t Value) {
    return PmicGaugeWriteMask(Address,Value)!=0U;
}

MALI_RESULT MtkSpmPmicPrmAcquireGaugeLease(uint64_t *LeaseToken) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || LeaseToken==NULL)return MaliInvalid;
    Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
        MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE|MTK_PMIC_BROKER_CAP_GAUGE_LEASE,&Pinned);
    if(Result!=MaliOk)goto Exit;
    Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
        MtkPmicBrokerAcquireGaugeLease,0,0,0,0,FALSE,&Pinned,&JobGeneration,
        &FinalValue,&FinalResult);
    if(Result!=MaliOk)goto Exit;
    if(!JobGeneration || FinalValue!=0U || FinalResult!=MtkPmicBrokerResultSuccess) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    if(Result==MaliOk)*LeaseToken=JobGeneration;
    PmicKeyClientLeave();
    return Result;
}

static MALI_RESULT PmicPrmReleaseGaugeOnce(uint64_t LeaseToken) {
    PRM_INTERFACE Interface;
    MTK_PMIC_BROKER_REQUEST Request;
    BOOLEAN Locked=FALSE,Pinned=FALSE,Invoked=FALSE;
    NTSTATUS Status;
    MALI_RESULT Result;
    Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
        MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE|MTK_PMIC_BROKER_CAP_GAUGE_LEASE,&Pinned);
    if(Result!=MaliOk)goto Exit;
    RtlZeroMemory(&Request,sizeof(Request));
    Request.Size=sizeof(Request);
    Request.Version=MTK_PMIC_BROKER_VERSION_GAUGE;
    Request.Operation=MtkPmicBrokerReleaseGaugeLease;
    Request.Generation=LeaseToken;
    Status=PmicV2Call(&Interface,&Request,MTK_PMIC_BROKER_VERSION_GAUGE,
        MtkPmicBrokerReleaseGaugeLease,LeaseToken,0,0,&Invoked);
    if(Status==STATUS_DEVICE_BUSY) {
        Result=MaliBusy;
        goto Exit;
    }
    if(Status!=STATUS_SUCCESS) {
        Pinned=Invoked;
        Result=MaliFault;
        goto Exit;
    }
    if(Request.State!=MtkPmicBrokerStateIdle ||
       Request.Result!=MtkPmicBrokerResultSuccess ||
       Request.Generation<LeaseToken || Request.Address || Request.Value) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    PmicKeyClientLeave();
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReleaseGaugeLease(uint64_t LeaseToken) {
    MALI_RESULT Result;
    ULONGLONG Since;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !LeaseToken)return MaliInvalid;
    Since=PmicNow();
    /* Retry only an unexecuted release. Close the session between attempts
       so a sibling client can finish its operation. */
    do Result=PmicPrmReleaseGaugeOnce(LeaseToken);
    while(Result==MaliBusy && PmicPrmRetryPause(&Since));
    return Result;
}

MALI_RESULT MtkSpmPmicPrmGaugeRead16(
    uint64_t LeaseToken,uint32_t Address,uint16_t *Value) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !LeaseToken || !Value ||
       !PmicGaugeReadAddressAllowed(Address))return MaliInvalid;
    Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
        MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE|MTK_PMIC_BROKER_CAP_GAUGE_LEASE,&Pinned);
    if(Result!=MaliOk)goto Exit;
    Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
        MtkPmicBrokerBeginGaugeRead,LeaseToken,Address,0,0,FALSE,&Pinned,
        &JobGeneration,&FinalValue,&FinalResult);
    if(Result!=MaliOk)goto Exit;
    if(FinalResult!=MtkPmicBrokerResultSuccess || FinalValue>0xFFFFU) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    if(Result==MaliOk)*Value=(uint16_t)FinalValue;
    PmicKeyClientLeave();
    return Result;
}

MALI_RESULT MtkSpmPmicPrmGaugeWrite16(
    uint64_t LeaseToken,uint32_t Address,uint16_t Value) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !LeaseToken ||
       !PmicGaugeWriteAllowed(Address,Value))return MaliInvalid;
    Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
        MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE|MTK_PMIC_BROKER_CAP_GAUGE_LEASE,&Pinned);
    if(Result!=MaliOk)goto Exit;
    Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
        MtkPmicBrokerBeginGaugeWrite,LeaseToken,Address,Value,Value,TRUE,&Pinned,
        &JobGeneration,&FinalValue,&FinalResult);
    if(Result!=MaliOk)goto Exit;
    if(FinalResult!=MtkPmicBrokerResultSuccess || FinalValue!=Value) {
        Pinned=TRUE;
        Result=MaliFault;
        goto Exit;
    }
    Result=MaliOk;
Exit:
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    PmicKeyClientLeave();
    return Result;
}


static BOOLEAN PmicBatteryAdcParameters(
    MTK_PMIC_BATTERY_ADC_CHANNEL Channel,
    uint16_t *Request,
    uint32_t *Address,
    uint16_t *Mask,
    ULONG *ConversionUs)
{
    if(!Request || !Address || !Mask || !ConversionUs)return FALSE;
    switch(Channel) {
    case MtkPmicBatteryAdcVoltage:
        *Request=1U;*Address=0x1088U;*Mask=0x7FFFU;*ConversionUs=1280U;return TRUE;
    case MtkPmicBatteryAdcTemperature:
        *Request=8U;*Address=0x108EU;*Mask=0x0FFFU;*ConversionUs=80U;return TRUE;
    case MtkPmicBatteryAdcChipTemperature:
        *Request=16U;*Address=0x1090U;*Mask=0x0FFFU;*ConversionUs=80U;return TRUE;
    case MtkPmicBatteryAdcBifVoltage:
        *Request=0x0800U;*Address=PMIC_AUXADC_BIF_VOLTAGE_ADDRESS;*Mask=0x0FFFU;*ConversionUs=80U;return TRUE;
    default:
        return FALSE;
    }
}

static BOOLEAN PmicBatteryAdcDelay(ULONG Microseconds) {
    LARGE_INTEGER Interval;
    Interval.QuadPart=-(LONGLONG)Microseconds*10;
    return KeDelayExecutionThread(KernelMode,FALSE,&Interval)==STATUS_SUCCESS;
}

static MALI_RESULT PmicBatteryAdcReadWithLease(
    uint64_t Lease,MTK_PMIC_BATTERY_ADC_CHANNEL Channel,uint16_t *Sample,
    BOOLEAN *LeaseMustBeRetained) {
    uint16_t Request,Mask,Value=0,Raw=0,BifControl=0,BifVerify=0;
    uint32_t Address;
    ULONG ConversionUs;
    ULONGLONG Started;
    BOOLEAN Ready=FALSE,BifRestoreNeeded=FALSE;
    MALI_RESULT Result,RestoreResult=MaliOk,VerifyResult=MaliOk;

    if(!Lease || !Sample || !LeaseMustBeRetained ||
       !PmicBatteryAdcParameters(Channel,&Request,&Address,&Mask,&ConversionUs))
        return MaliInvalid;
    *LeaseMustBeRetained=FALSE;
    if(Channel==MtkPmicBatteryAdcBifVoltage) {
        if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0)
            return MaliFault;
        Result=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,&BifControl);
        if(Result==MaliOk && (BifControl&PMIC_AUXADC_BIF_DISABLE)!=0U) {
            /* Mark ownership before the write: a timeout may still have changed the PMIC. */
            BifRestoreNeeded=TRUE;
            Result=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,
                (uint16_t)(BifControl&~PMIC_AUXADC_BIF_DISABLE));
            if(Result==MaliOk) {
                Result=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,&BifVerify);
                if(Result==MaliOk && (BifVerify&PMIC_AUXADC_BIF_DISABLE)!=0U)
                    Result=MaliFault;
            }
        }
    } else {
        Result=MaliOk;
    }
    if(Result==MaliOk)
        Result=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_AUXADC_REQUEST_ADDRESS,Request);
    if(Result==MaliOk && !PmicBatteryAdcDelay(ConversionUs))Result=MaliFault;
    Started=PmicNow();
    while(Result==MaliOk) {
        Result=MtkSpmPmicPrmGaugeRead16(Lease,Address,&Value);
        if(Result!=MaliOk)break;
        if(Value&PMIC_AUXADC_READY) {
            Raw=(uint16_t)(Value&Mask);
            Ready=TRUE;
            break;
        }
        if(PmicNow()-Started>=PMIC_AUXADC_POLL_TIMEOUT_100NS) {
            Result=MaliTimeout;
            break;
        }
        if(!PmicBatteryAdcDelay(PMIC_AUXADC_POLL_DELAY_US)) {
            Result=MaliFault;
            break;
        }
    }
    if(Result==MaliOk && !Ready)Result=MaliTimeout;
    if(BifRestoreNeeded) {
        RestoreResult=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,BifControl);
        VerifyResult=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,&BifVerify);
        if(VerifyResult!=MaliOk ||
           ((BifVerify^BifControl)&PMIC_AUXADC_BIF_DISABLE)!=0U) {
            InterlockedExchange(&PmicBatteryBifRestoreFault,1);
            PmicBatteryGaugeCore.Quarantined=1;
            PmicBatteryGaugeCore.Owned=1;
            *LeaseMustBeRetained=TRUE;
            return MaliFault;
        }
        if(Result==MaliOk && RestoreResult!=MaliOk)Result=RestoreResult;
    }
    if(Result==MaliOk)*Sample=Raw;
    return Result;
}

static void PmicBatteryQuarantineGauge(void) {
    InterlockedExchange(&PmicBatteryTrimRestoreFault,1);
    PmicBatteryGaugeCore.Quarantined=1;
    PmicBatteryGaugeCore.Owned=1;
}

typedef enum {
    AccdetCheckTrim, AccdetSelectTrim, AccdetTriggerAdc, AccdetReadAdc,
    AccdetEnable, AccdetIrq, AccdetAb
} PMIC_ACCDET_JOB;
static MALI_RESULT PmicAccdetJob(uint64_t Lease, PMIC_ACCDET_JOB Operation, uint16_t *Output);

static MALI_RESULT PmicBatteryReadFuseWordWithLease(
    uint64_t Lease,uint16_t Row,uint16_t *Trigger,uint16_t *FuseWord) {
    ULONGLONG Started;
    uint16_t Busy=0,Sample=0;
    MALI_RESULT Status;
    if(!Lease || !Trigger || !FuseWord)return MaliInvalid;
    if(Row==MTK_PMIC_ACCDET_TRIM_ROW)
        Status=PmicAccdetJob(Lease,AccdetSelectTrim,NULL);
    else if(PmicFuseRowAllowed(Row))
        Status=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_OTP_ROW,Row);
    else return MaliInvalid;
    if(Status!=MaliOk)return Status;
    if(!PmicBatteryAdcDelay(40U))return MaliFault;
    *Trigger^=1U;
    Status=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_OTP_READ_TRIGGER,*Trigger);
    if(Status!=MaliOk)return Status;
    if(!PmicBatteryAdcDelay(50U))return MaliFault;
    Started=PmicNow();
    for(ULONG Poll=0;Poll<PMIC_PRM_MAX_POLLS;++Poll) {
        Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_BUSY,&Busy);
        if(Status!=MaliOk)return Status;
        if((Busy&1U)==0U) {
            if(!PmicBatteryAdcDelay(80U))return MaliFault;
            Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_DATA,&Sample);
            if(Status==MaliOk)*FuseWord=Sample;
            return Status;
        }
        if(PmicNow()-Started>=PMIC_OTP_POLL_TIMEOUT_100NS)
            return MaliTimeout;
        if(!PmicBatteryAdcDelay(PMIC_OTP_POLL_DELAY_US))return MaliFault;
    }
    return MaliTimeout;
}

static MALI_RESULT PmicReadCellWithLease(
    uint64_t Lease,uint16_t First,uint16_t *Words,ULONG Count,BOOLEAN *LeaseMustBeRetained) {
    static const struct {uint16_t Base,Mask,SetAlias,ClearAlias;} ClockGates[]={
        {0x012AU,0x0004U,0x012CU,0x012EU},
        {0x010CU,0x0010U,0x010EU,0x0110U}
    };
    uint16_t GateBits[RTL_NUMBER_OF(ClockGates)]={0};
    uint16_t Value=0,Trigger=0;
    BOOLEAN RestoreReadEnable=FALSE,RestoreFailed=FALSE;
    MALI_RESULT Status=MaliOk,WriteStatus,VerifyStatus;
    ULONG Index;
    if(!Lease || !Words || !LeaseMustBeRetained)return MaliInvalid;
    *LeaseMustBeRetained=FALSE;
    if(InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0)
        return MaliFault;

    for(Index=0;Index<RTL_NUMBER_OF(ClockGates);Index++) {
        Status=MtkSpmPmicPrmGaugeRead16(Lease,ClockGates[Index].Base,&Value);
        if(Status!=MaliOk)goto Restore;
        GateBits[Index]=(uint16_t)(Value&ClockGates[Index].Mask);
    }
    for(Index=0;Index<RTL_NUMBER_OF(ClockGates);Index++) {
        if(GateBits[Index]==0U)continue;
        Status=MtkSpmPmicPrmGaugeWrite16(Lease,ClockGates[Index].ClearAlias,ClockGates[Index].Mask);
        if(Status!=MaliOk)goto Restore;
        Status=MtkSpmPmicPrmGaugeRead16(Lease,ClockGates[Index].Base,&Value);
        if(Status!=MaliOk || (Value&ClockGates[Index].Mask)!=0U) {
            if(Status==MaliOk)Status=MaliFault;
            goto Restore;
        }
    }
    Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_ENABLE,&Value);
    if(Status!=MaliOk)goto Restore;
    /* RG_OTP_RD_SW (bit 0) selects software reads; it is not an owner flag.
       The stock mt635x-efuse driver sets it without looking and clears it
       when done, and the boot chain leaves it at 1 on this tablet (every
       Windows snapshot found 0x0001 before any OTP read of ours). The
       gauge lease already keeps other PRM clients off the OTP engine, and
       RD_BUSY below tells whether a read is still running. Treat 1 as the
       inherited state and finish with 0, the state the stock driver leaves.
       Only bits outside the field are unexplained. */
    if((Value&~1U)!=0U) {Status=PmicBusyRegister(1U,Value);goto Restore;}
    Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_BUSY,&Value);
    if(Status!=MaliOk)goto Restore;
    if((Value&1U)!=0U) {Status=PmicBusyRegister(2U,Value);goto Restore;}
    Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_TRIGGER,&Trigger);
    if(Status!=MaliOk)goto Restore;
    if(Trigger>1U) {Status=MaliFault;goto Restore;}

    /* A timed-out write can still take effect, so own cleanup before issuing it. */
    RestoreReadEnable=TRUE;
    Status=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_OTP_READ_ENABLE,1U);
    if(Status!=MaliOk)goto Restore;
    Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_ENABLE,&Value);
    if(Status!=MaliOk || Value!=1U) {
        if(Status==MaliOk)Status=MaliFault;
        goto Restore;
    }
    for(Index=0;Index<Count;Index++) {
        Status=PmicBatteryReadFuseWordWithLease(Lease,
            (uint16_t)(First+2U*Index),&Trigger,&Words[Index]);
        if(Status!=MaliOk)goto Restore;
    }

Restore:
    if(RestoreReadEnable) {
        WriteStatus=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_OTP_READ_ENABLE,0U);
        VerifyStatus=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_ENABLE,&Value);
        if(VerifyStatus!=MaliOk || Value!=0U)RestoreFailed=TRUE;
        else if(Status==MaliOk && WriteStatus!=MaliOk)Status=WriteStatus;
    }
    for(Index=0;Index<RTL_NUMBER_OF(ClockGates);Index++) {
        if(GateBits[Index]==0U)continue;
        WriteStatus=MtkSpmPmicPrmGaugeWrite16(Lease,ClockGates[Index].SetAlias,ClockGates[Index].Mask);
        VerifyStatus=MtkSpmPmicPrmGaugeRead16(Lease,ClockGates[Index].Base,&Value);
        if(VerifyStatus!=MaliOk ||
           (Value&ClockGates[Index].Mask)!=GateBits[Index])RestoreFailed=TRUE;
        else if(Status==MaliOk && WriteStatus!=MaliOk)Status=WriteStatus;
    }
    if(RestoreFailed) {
        PmicBatteryQuarantineGauge();
        *LeaseMustBeRetained=TRUE;
        return MaliFault;
    }
    return Status;
}

static MALI_RESULT PmicBatteryReadVoltageTrimWithLease(
    uint64_t Lease,MTK_GAUGE_VOLTAGE_TRIM *Trim,BOOLEAN *LeaseMustBeRetained) {
    MTK_GAUGE_VOLTAGE_TRIM Sample={0};
    MALI_RESULT Status;
    if(!Lease || !Trim || !LeaseMustBeRetained)return MaliInvalid;
    *LeaseMustBeRetained=FALSE;
    if(InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0)
        return MaliFault;

    /* The stock driver samples AUXADC temperature trims before gating clocks for OTP. */
    Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_DIE_TEMP_TRIM,&Sample.DieTemperature);
    if(Status!=MaliOk)return Status;
    if((Sample.DieTemperature&0x0100U)!=0U) {
        Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_TEMP_REF_TRIM,&Sample.TemperatureReference);
        if(Status==MaliOk)
            Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_TEMP_SLOPE_TRIM,&Sample.TemperatureSlope);
    }
    if(Status!=MaliOk)return Status;
    Status=PmicReadCellWithLease(Lease,PMIC_OTP_FUSE_ROW_FIRST,Sample.Fuse,
                                RTL_NUMBER_OF(Sample.Fuse),LeaseMustBeRetained);
    if(Status==MaliOk)*Trim=Sample;
    return Status;
}

MALI_RESULT MtkSpmPmicPrmReadThermalSite(uint32_t Site,uint16_t *Raw,uint16_t *Trim) {
    static const uint16_t Outputs[]={0x1090U,0x10D4U,0x10D6U,0x10D8U};
    uint64_t Lease=0;
    uint16_t Words[6]={0},Value=0;
    BOOLEAN Retain=FALSE;
    MALI_RESULT Status;
    ULONGLONG Started;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Raw || Site>=RTL_NUMBER_OF(Outputs))
        return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,1U);
    if(PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0) {
        Status=MaliFault;
        goto Exit;
    }
    Status=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Status!=MaliOk)goto Exit;
    if(Trim) {
        Status=PmicReadCellWithLease(Lease,0x40U,Words,RTL_NUMBER_OF(Words),&Retain);
        if(Status!=MaliOk)goto Release;
    }
    if(!Site) {
        Status=PmicBatteryAdcReadWithLease(Lease,MtkPmicBatteryAdcChipTemperature,&Value,&Retain);
    } else {
        Status=MtkSpmPmicPrmGaugeWrite16(Lease,0x110AU,(uint16_t)(0x80U<<Site));
        if(Status!=MaliOk)goto Release;
        if(!PmicBatteryAdcDelay(80U)) {Status=MaliFault;goto Release;}
        Started=PmicNow();
        for(;;) {
            Status=MtkSpmPmicPrmGaugeRead16(Lease,Outputs[Site],&Value);
            if(Status!=MaliOk)break;
            if(Value&PMIC_AUXADC_READY) {Value&=0x0FFFU;break;}
            if(PmicNow()-Started>=PMIC_AUXADC_POLL_TIMEOUT_100NS) {Status=MaliTimeout;break;}
            if(!PmicBatteryAdcDelay(PMIC_AUXADC_POLL_DELAY_US)) {Status=MaliFault;break;}
        }
    }
Release:
    if(!Retain && MtkSpmPmicPrmReleaseGaugeLease(Lease)!=MaliOk) {
        PmicBatteryQuarantineGauge();
        Status=MaliFault;
    }
    if(Status==MaliOk) {
        *Raw=Value;
        if(Trim)for(ULONG Index=0;Index<RTL_NUMBER_OF(Words);Index++)Trim[Index]=Words[Index];
    }
Exit:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Status;
}

MALI_RESULT MtkSpmPmicPrmReadBatteryVoltageMv(uint16_t *Millivolts) {
    uint64_t Lease=0;
    MTK_GAUGE_VOLTAGE_TRIM Trim;
    uint16_t BatteryAdc=0,ChipAdc=0,Sample=0;
    BOOLEAN Retain=FALSE,TrimLoaded=FALSE;
    MALI_RESULT Status,ReleaseStatus;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Millivolts)return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,2U);
    if(InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Status=MaliFault;
        goto Exit;
    }
    Status=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Status!=MaliOk)goto Exit;
    if(PmicBatteryVoltageTrimValid) {
        Trim=PmicBatteryVoltageTrim;
    } else {
        Status=PmicBatteryReadVoltageTrimWithLease(Lease,&Trim,&Retain);
        if(Status!=MaliOk)goto Release;
        TrimLoaded=TRUE;
    }
    Status=PmicBatteryAdcReadWithLease(Lease,MtkPmicBatteryAdcVoltage,&BatteryAdc,&Retain);
    if(Status!=MaliOk)goto Release;
    Status=PmicBatteryAdcReadWithLease(Lease,MtkPmicBatteryAdcChipTemperature,&ChipAdc,&Retain);
    if(Status!=MaliOk)goto Release;
    if(MtkGaugeCalibrateVoltage(BatteryAdc,ChipAdc,&Trim,&Sample)!=MtkGaugeOk) {
        Status=MaliInvalid;
        goto Release;
    }
Release:
    if(Retain) {
        InterlockedExchange(&PmicBatteryCurrentBusy,0);
        return Status;
    }
    ReleaseStatus=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(ReleaseStatus!=MaliOk) {
        PmicBatteryQuarantineGauge();
        InterlockedExchange(&PmicBatteryCurrentBusy,0);
        return MaliFault;
    }
    if(TrimLoaded) {
        PmicBatteryVoltageTrim=Trim;
        PmicBatteryVoltageTrimValid=TRUE;
    }
    if(Status==MaliOk)*Millivolts=Sample;
Exit:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Status;
}

MALI_RESULT MtkSpmPmicPrmReadBatterySnapshotEx(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot,uint8_t *TemperatureInvalid,uint8_t *VoltageOnly) {
    return MtkSpmPmicPrmReadBatterySnapshotSeed(Snapshot,TemperatureInvalid,VoltageOnly,NULL);
}

MALI_RESULT MtkSpmPmicPrmReadBatterySnapshot(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot,uint8_t *TemperatureInvalid) {
    return MtkSpmPmicPrmReadBatterySnapshotEx(Snapshot,TemperatureInvalid,NULL);
}

static MALI_RESULT PmicBatterySnapshotSeedInner(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot,uint8_t *TemperatureInvalid,uint8_t *VoltageOnly,
    uint8_t *StoredSocPercent) {
    static const MTK_GAUGE_IO Io={
        &PmicBatteryCurrentContext,NULL,NULL,PmicBatteryCurrentRead16,PmicBatteryCurrentWrite16
    };
    MTK_PMIC_BATTERY_SNAPSHOT Sample={0};
    MTK_GAUGE_VOLTAGE_TRIM Trim;
    uint64_t Lease=0;
    BOOLEAN Retain=FALSE,TrimLoaded=FALSE;
    BOOLEAN TemperatureConversionFailed=FALSE,Partial=FALSE;
    MTK_GAUGE_RESULT GaugeStatus;
    MALI_RESULT Status,ReleaseStatus;
    if(TemperatureInvalid)*TemperatureInvalid=0;
    if(VoltageOnly)*VoltageOnly=0;
    if(StoredSocPercent)*StoredSocPercent=UINT8_MAX;
    uint8_t Seed=UINT8_MAX;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Snapshot)return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,3U);
    if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0 ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Status=MaliFault;
        goto Exit;
    }
    Status=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Status!=MaliOk)goto Exit;
    PmicBatteryCurrentContext.LeaseToken=Lease;
    PmicBatteryCurrentContext.FirstFailure=MaliOk;
    if(PmicBatteryVoltageTrimValid) {
        Trim=PmicBatteryVoltageTrim;
    } else {
        Status=PmicBatteryReadVoltageTrimWithLease(Lease,&Trim,&Retain);
        if(Status!=MaliOk)goto Release;
        TrimLoaded=TRUE;
    }
    Status=PmicBatteryAdcReadWithLease(
        Lease,MtkPmicBatteryAdcVoltage,&Sample.BatteryAdcRaw,&Retain);
    if(Status!=MaliOk)goto Release;
    Status=PmicBatteryAdcReadWithLease(
        Lease,MtkPmicBatteryAdcChipTemperature,&Sample.ChipTemperatureAdcRaw,&Retain);
    if(Status!=MaliOk)goto Release;
    Status=PmicBatteryAdcReadWithLease(
        Lease,MtkPmicBatteryAdcTemperature,&Sample.ThermistorAdcRaw,&Retain);
    if(Status!=MaliOk)goto Release;

    GaugeStatus=MtkGaugeReadCurrentInLease(
        &PmicBatteryGaugeCore,&Io,&Sample.CurrentRaw);
    if(GaugeStatus==MtkGaugeQuarantined) {
        Retain=TRUE;
        Status=MaliFault;
    } else if(GaugeStatus==MtkGaugeBusy) {
        Status=PmicBatteryCurrentContext.FirstFailure==MaliOk?PmicBusyLocal(MtkPmicBusySourceGauge,2U):PmicBatteryCurrentContext.FirstFailure;
        if(VoltageOnly && PmicBatteryCurrentContext.FirstFailure==MaliOk &&
           !PmicBatteryGaugeCore.Owned && !PmicBatteryGaugeCore.Quarantined &&
           MtkGaugeCalibrateVoltage(Sample.BatteryAdcRaw,Sample.ChipTemperatureAdcRaw,
                                    &Trim,&Sample.BatteryVoltageMv)==MtkGaugeOk) {
            /* The successful FG control read saw a foreign latch. The
               gauge core did not write it; do not acquire it or run BIF. */
            Partial=TRUE;
            Sample.ThermistorAdcRaw=0;
            Sample.CurrentRaw=0;
            Status=MaliOk;
            goto Release;
        }
    } else if(GaugeStatus==MtkGaugeTimeout) {
        Status=MaliTimeout;
    } else if(GaugeStatus==MtkGaugeInvalid) {
        Status=MaliInvalid;
    } else if(GaugeStatus!=MtkGaugeOk) {
        Status=PmicBatteryCurrentContext.FirstFailure==MaliOk?MaliFault:PmicBatteryCurrentContext.FirstFailure;
    } else {
        Status=MaliOk;
    }
    if(Status!=MaliOk)goto Release;

    Status=PmicBatteryAdcReadWithLease(
        Lease,MtkPmicBatteryAdcBifVoltage,&Sample.BifAdcRaw,&Retain);
    if(Status!=MaliOk)goto Release;
    if(MtkGaugeCalibrateVoltage(
        Sample.BatteryAdcRaw,Sample.ChipTemperatureAdcRaw,&Trim,
        &Sample.BatteryVoltageMv)!=MtkGaugeOk ||
       MtkGaugeConvertCurrent(
        Sample.CurrentRaw,MTK_GAUGE_CURRENT_SENSE_INTERNAL,
        MTK_GAUGE_CURRENT_TUNE_INTERNAL,&Sample.BatteryCurrentStockUnits)!=MtkGaugeOk) {
        Status=MaliInvalid;
        goto Release;
    }
    if(MtkGaugeBatteryTemperature(
        Sample.ThermistorAdcRaw,Sample.BifAdcRaw,Sample.CurrentRaw,
        &Sample.BatteryTemperatureDeciC)!=MtkGaugeOk) {
        TemperatureConversionFailed=TRUE;
        Status=MaliInvalid;
    }
Release:
    /* The stock mt6358_battery.ko writes its calculated SOC here. This
       is retained state, not a hardware measurement. Only request it
       for a cold anchor after an otherwise complete sample, and keep it
       inside the existing gauge lease. Zero can also mean no seed. */
    if(Status==MaliOk && !Retain && !Partial && StoredSocPercent) {
        uint16_t Saved=0;
        if(MtkSpmPmicPrmGaugeRead16(Lease,PMIC_FG_AL_SOC_ADDRESS,&Saved)==MaliOk &&
           (Saved>>9)>0U && (Saved>>9)<=100U) Seed=(uint8_t)(Saved>>9);
    }
    if(Retain) {
        InterlockedExchange(&PmicBatteryCurrentBusy,0);
        return Status;
    }
    ReleaseStatus=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(ReleaseStatus!=MaliOk) {
        PmicBatteryQuarantineGauge();
        InterlockedExchange(&PmicBatteryCurrentBusy,0);
        return MaliFault;
    }
    PmicBatteryCurrentContext.LeaseToken=0;
    if(TrimLoaded) {
        PmicBatteryVoltageTrim=Trim;
        PmicBatteryVoltageTrimValid=TRUE;
    }
    if(Status==MaliOk) {
        *Snapshot=Sample;
        if(Partial && VoltageOnly)*VoltageOnly=1;
        if(StoredSocPercent)*StoredSocPercent=Seed;
    } else if(TemperatureConversionFailed && TemperatureInvalid)*TemperatureInvalid=1;
Exit:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Status;
}

MALI_RESULT MtkSpmPmicPrmReadBatteryAdcRaw(
    MTK_PMIC_BATTERY_ADC_CHANNEL Channel,uint16_t *Sample) {
    uint16_t Request,Mask,Raw=0;
    uint32_t Address;
    ULONG ConversionUs;
    uint64_t Lease=0;
    BOOLEAN Retain=FALSE;
    MALI_RESULT Result,ReleaseResult;

    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Sample ||
       !PmicBatteryAdcParameters(Channel,&Request,&Address,&Mask,&ConversionUs))
        return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,4U);
    if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0 ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Result=MaliFault;goto ExitRaw;
    }
    Result=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Result!=MaliOk)goto ExitRaw;
    Result=PmicBatteryAdcReadWithLease(Lease,Channel,&Raw,&Retain);
    if(Retain)goto ExitRaw;
    ReleaseResult=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(ReleaseResult!=MaliOk) {
        PmicBatteryQuarantineGauge();
        Result=MaliFault;goto ExitRaw;
    }
    if(Result==MaliOk)*Sample=Raw;
ExitRaw:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Result;
}

/* Probe the exact capability before touching a selector or trigger.
 * The v5 lease remains held through the entire read and restoration. */
static MALI_RESULT PmicAccdetJob(uint64_t Lease, PMIC_ACCDET_JOB Operation, uint16_t *Output) {
    PRM_INTERFACE Interface;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    BOOLEAN Trim=Operation==AccdetCheckTrim || Operation==AccdetSelectTrim;
    BOOLEAN Write=Trim || Operation==AccdetTriggerAdc;
    uint16_t Version=Trim?MTK_PMIC_BROKER_VERSION_ACCDET_TRIM:MTK_PMIC_BROKER_VERSION_ACCDET;
    uint32_t Capability=Trim?MTK_PMIC_BROKER_CAP_ACCDET_TRIM:MTK_PMIC_BROKER_CAP_ACCDET_ADC;
    uint32_t Address=Trim?PMIC_OTP_ROW:(Write?MTK_PMIC_ACCDET_REQUEST_ADDRESS:MTK_PMIC_ACCDET_ADC_ADDRESS);
    uint64_t Job=0;
    uint32_t Value=0,Terminal=0;
    uint32_t Input=Trim?MTK_PMIC_ACCDET_TRIM_ROW:(Write?MTK_PMIC_ACCDET_REQUEST_BIT:0);
    if(!Lease || (!Write && !Output) || (unsigned)Operation>AccdetAb)return MaliInvalid;
    if(Operation>=AccdetEnable) {
        Version=MTK_PMIC_BROKER_VERSION_ACCDET_STATE;
        Capability=MTK_PMIC_BROKER_CAP_ACCDET_STATE;
        Address=Operation==AccdetEnable?MTK_PMIC_ACCDET_ENABLE_ADDRESS:
                Operation==AccdetIrq?MTK_PMIC_ACCDET_IRQ_ADDRESS:MTK_PMIC_ACCDET_AB_ADDRESS;
    }
    MALI_RESULT Result=PmicKeyClientEnter();
    if(Result!=MaliOk)return Result;
    Result=PmicKeyOpen(&Interface,&Locked);
    if(Result!=MaliOk)return Result;
    Result=PmicV2QueryLocked(&Interface,Version,Capability,&Pinned);
    if(Result==MaliOk && Operation!=AccdetCheckTrim) {
        Result=PmicV2RunJobLocked(&Interface,Version,
            Write?MtkPmicBrokerBeginGaugeWrite:MtkPmicBrokerBeginGaugeRead,Lease,
            Address,Input,Input,Write,&Pinned,&Job,&Value,&Terminal);
        if(Result==MaliOk && (Terminal!=MtkPmicBrokerResultSuccess || Value>0xFFFFU)) {
            Pinned=TRUE;
            Result=MaliFault;
        }
    }
    Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
    if(Result==MaliOk && !Write)*Output=(uint16_t)Value;
    PmicKeyClientLeave();
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadAccdetTrim(uint8_t *Trim) {
    uint64_t Lease=0;
    uint16_t Word=0;
    BOOLEAN Retain=FALSE;
    MALI_RESULT Result;
    if(!Trim || KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,5U);
    if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0 ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Result=MaliFault;goto Exit;
    }
    Result=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Result!=MaliOk)goto Exit;
    Result=PmicAccdetJob(Lease,AccdetCheckTrim,NULL);
    if(Result==MaliOk)
        Result=PmicReadCellWithLease(Lease,MTK_PMIC_ACCDET_TRIM_ROW,&Word,1,&Retain);
    if(Retain)goto Exit;
    if(MtkSpmPmicPrmReleaseGaugeLease(Lease)!=MaliOk) {
        PmicBatteryQuarantineGauge();
        Result=MaliFault;
    }
    if(Result==MaliOk)*Trim=(uint8_t)Word;
Exit:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Result;
}

static MALI_RESULT PmicAccdetConfigStep(PRM_INTERFACE *Interface,uint64_t Lease,
    unsigned Index,MTK_PMIC_ACCDET_ACTION Action,BOOLEAN *Pinned) {
    uint64_t Job;
    uint32_t Value,Terminal;
    MALI_RESULT Result=PmicV2RunJobLocked(Interface,MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG,
        MtkPmicBrokerBeginGaugeWrite,Lease,MtkPmicAccdetProfile()[Index].Address,
        Action,Action,TRUE,Pinned,&Job,&Value,&Terminal);
    return Result==MaliOk ? PmicBrokerResult(Terminal) : Result;
}

static MALI_RESULT PmicAccdetRestoreLocked(PRM_INTERFACE *Interface,uint64_t Lease,BOOLEAN *Pinned) {
    MALI_RESULT Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetDisable,Pinned);
    /* Stop the comparator before restoring clocks and bias. Restore CON1
       last, after all other fields are back to their inherited state. */
    if(Result!=MaliOk)return Result;
    MALI_RESULT FirstFailure=MaliOk;
    for(unsigned Index=MtkAccdetRegisterCount;Index!=0 && !*Pinned;) {
        --Index;
        /* Keep the detector clock running and its interrupts disabled
           while a dependent field still needs to be restored. */
        if(FirstFailure!=MaliOk && Index<=MtkAccdetClockIndex)break;
        Result=PmicAccdetConfigStep(Interface,Lease,Index,MtkAccdetRestore,Pinned);
        if(FirstFailure==MaliOk && Result!=MaliOk)FirstFailure=Result;
    }
    return FirstFailure;
}

static MALI_RESULT PmicAccdetEnableLocked(PRM_INTERFACE *Interface,uint64_t Lease,
                                         BOOLEAN *Pinned,uint8_t *RestorePending) {
    MALI_RESULT Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetApply,Pinned);
    if(Result==MaliOk || Result==MaliFault || *Pinned)*RestorePending=1;
    for(unsigned Index=1;Result==MaliOk && Index<MtkAccdetBeforeInitCount;++Index)
        Result=PmicAccdetConfigStep(Interface,Lease,Index,MtkAccdetApply,Pinned);
    if(Result==MaliOk)
        Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetAssertInit,Pinned);
    if(Result==MaliOk && !PmicBatteryAdcDelay(2000))Result=MaliFault;
    if(Result==MaliOk)
        Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetClearInit,Pinned);
    if(Result==MaliOk && !PmicBatteryAdcDelay(1000))Result=MaliFault;
    for(unsigned Index=MtkAccdetBeforeInitCount;Result==MaliOk && Index<MtkAccdetRegisterCount;++Index)
        Result=PmicAccdetConfigStep(Interface,Lease,Index,MtkAccdetApply,Pinned);
    if(Result==MaliOk)
        Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetEnable,Pinned);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmConfigureAccdet(uint8_t Enable,uint8_t *RestorePending) {
    PRM_INTERFACE Interface;
    uint64_t Lease=0;
    BOOLEAN Locked=FALSE,Pinned=FALSE;
    MALI_RESULT Result;
    if(!RestorePending || Enable>1 || *RestorePending>1 ||
       KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    if(Enable && *RestorePending)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,0x20U);
    if(!Enable && !*RestorePending)return MaliOk;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,6U);
    if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0 ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Result=MaliFault;
        goto ExitAccdet;
    }
    Result=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Result!=MaliOk)goto ExitAccdet;
    Result=PmicKeyClientEnter();
    if(Result==MaliOk)Result=PmicKeyOpen(&Interface,&Locked);
    if(Result==MaliOk) {
        Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG,
                                MTK_PMIC_BROKER_CAP_ACCDET_CONFIG,&Pinned);
        if(Result==MaliOk) {
            if(Enable)Result=PmicAccdetEnableLocked(&Interface,Lease,&Pinned,RestorePending);
            if(*RestorePending && !Pinned && (!Enable || Result!=MaliOk)) {
                MALI_RESULT Restore=PmicAccdetRestoreLocked(&Interface,Lease,&Pinned);
                if(Restore==MaliOk)*RestorePending=0;
                else Result=Restore;
            }
        }
        Result=PmicKeyClose(&Interface,&Locked,Pinned,Result);
        PmicKeyClientLeave();
    }
    if(MtkSpmPmicPrmReleaseGaugeLease(Lease)!=MaliOk) {
        PmicBatteryQuarantineGauge();
        Result=MaliFault;
    }
ExitAccdet:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadAccdetState(uint8_t *Ab) {
    uint64_t Lease=0;
    uint16_t Enable=0,Before=0,Memory=0,After=0;
    MALI_RESULT Result;
    if(!Ab || KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,7U);
    if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0 ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Result=MaliFault;goto Exit;
    }
    Result=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Result!=MaliOk)goto Exit;
    /* CON12 EINT0/1 bracket CON14. Do not acknowledge another owner's IRQ. */
    Result=PmicAccdetJob(Lease,AccdetEnable,&Enable);
    /* Type-C stock clears EINT0_EN before orientation measurement.
     * Leave an active EINT0 owner or sequence initialization untouched. */
    if(Result==MaliOk && (Enable&7U)!=1U)Result=MaliOffline;
    if(Result==MaliOk)Result=PmicAccdetJob(Lease,AccdetIrq,&Before);
    if(Result==MaliOk && (Before&12U))Result=MaliOffline;
    if(Result==MaliOk)Result=PmicAccdetJob(Lease,AccdetAb,&Memory);
    if(Result==MaliOk)Result=PmicAccdetJob(Lease,AccdetIrq,&After);
    if(Result==MaliOk && ((After&12U) || Memory==0xffffU))Result=MaliOffline;
    if(MtkSpmPmicPrmReleaseGaugeLease(Lease)!=MaliOk) {
        PmicBatteryQuarantineGauge();
        Result=MaliFault;
    }
    if(Result==MaliOk)*Ab=(uint8_t)((Memory>>6)&3U);
Exit:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadAccdetMv(uint16_t *Millivolts) {
    uint64_t Lease=0;
    uint16_t Sample=0;
    ULONGLONG Start,Now;
    MALI_RESULT Result;
    if(!Millivolts || KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,8U);
    if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0 ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Result=MaliFault;goto Exit;
    }
    Result=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Result!=MaliOk)goto Exit;
    Result=PmicAccdetJob(Lease,AccdetTriggerAdc,NULL);
    /* Stock mt635x-auxadc: eight conversions, ten microseconds each. */
    Start=PmicNow();
    if(Result==MaliOk && !PmicBatteryAdcDelay(80U))Result=MaliFault;
    for(ULONG Poll=0;Result==MaliOk;++Poll) {
        Now=PmicNow();
        if(Poll>=PMIC_PRM_MAX_POLLS || Now<Start || Now-Start>=PMIC_AUXADC_POLL_TIMEOUT_100NS) {
            Result=MaliTimeout;break;
        }
        Result=PmicAccdetJob(Lease,AccdetReadAdc,&Sample);
        if(Result!=MaliOk)break;
        Now=PmicNow();
        if(Now<Start || Now-Start>=PMIC_AUXADC_POLL_TIMEOUT_100NS) {
            Result=MaliTimeout;break;
        }
        if(Sample&PMIC_AUXADC_READY)break;
        if(!PmicBatteryAdcDelay(PMIC_AUXADC_POLL_DELAY_US))Result=MaliFault;
    }
    if(MtkSpmPmicPrmReleaseGaugeLease(Lease)!=MaliOk) {
        PmicBatteryQuarantineGauge();
        Result=MaliFault;
    }
    if(Result==MaliOk)*Millivolts=(uint16_t)(((Sample&0x0FFFU)*1800U)>>12);
Exit:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Result;
}

static int PmicBatteryCurrentAcquire(void *Context) {
    PMIC_BATTERY_CURRENT_CONTEXT *Battery=Context;
    if(!Battery || Battery->LeaseToken) {
        if(Battery)Battery->FirstFailure=PmicBusyLocal(MtkPmicBusySourceGauge,1U);
        return 0;
    }
    Battery->FirstFailure=MtkSpmPmicPrmAcquireGaugeLease(&Battery->LeaseToken);
    return Battery->FirstFailure==MaliOk;
}

static int PmicBatteryCurrentRelease(void *Context) {
    PMIC_BATTERY_CURRENT_CONTEXT *Battery=Context;
    if(!Battery || !Battery->LeaseToken)return 0;
    MALI_RESULT Status=MtkSpmPmicPrmReleaseGaugeLease(Battery->LeaseToken);
    if(Status==MaliOk)Battery->LeaseToken=0;
    /* The gauge core independently quarantines any failed release. */
    return Status==MaliOk;
}

static int PmicBatteryCurrentRead16(void *Context,uint16_t Address,uint16_t *Value) {
    PMIC_BATTERY_CURRENT_CONTEXT *Battery=Context;
    if(!Battery)return 0;
    MALI_RESULT Status=Battery->LeaseToken?
        MtkSpmPmicPrmGaugeRead16(Battery->LeaseToken,Address,Value):MaliFault;
    if(Battery->FirstFailure==MaliOk)Battery->FirstFailure=Status;
    return Status==MaliOk;
}

static int PmicBatteryCurrentWrite16(void *Context,uint16_t Address,uint16_t Value) {
    PMIC_BATTERY_CURRENT_CONTEXT *Battery=Context;
    if(!Battery)return 0;
    MALI_RESULT Status=Battery->LeaseToken?
        MtkSpmPmicPrmGaugeWrite16(Battery->LeaseToken,Address,Value):MaliFault;
    if(Battery->FirstFailure==MaliOk)Battery->FirstFailure=Status;
    return Status==MaliOk;
}

MALI_RESULT MtkSpmPmicPrmReadBatteryTemperatureDeciC(int32_t *DeciCelsius) {
    static const MTK_GAUGE_IO Io={
        &PmicBatteryCurrentContext,NULL,NULL,PmicBatteryCurrentRead16,PmicBatteryCurrentWrite16
    };
    uint64_t Lease=0;
    uint16_t Thermistor=0,Current=0,Bif=0;
    int32_t Sample=0;
    BOOLEAN Retain=FALSE;
    MTK_GAUGE_RESULT GaugeStatus;
    MALI_RESULT Status,ReleaseStatus;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !DeciCelsius)return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,9U);
    if(InterlockedCompareExchange(&PmicBatteryBifRestoreFault,0,0)!=0 ||
       InterlockedCompareExchange(&PmicBatteryTrimRestoreFault,0,0)!=0 ||
       PmicBatteryGaugeCore.Quarantined || PmicBatteryGaugeCore.Owned) {
        Status=MaliFault;goto Exit;
    }
    Status=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
    if(Status!=MaliOk)goto Exit;
    PmicBatteryCurrentContext.LeaseToken=Lease;
    PmicBatteryCurrentContext.FirstFailure=MaliOk;

    Status=PmicBatteryAdcReadWithLease(Lease,MtkPmicBatteryAdcTemperature,&Thermistor,&Retain);
    if(Status!=MaliOk)goto Release;
    GaugeStatus=MtkGaugeReadCurrentInLease(&PmicBatteryGaugeCore,&Io,&Current);
    if(GaugeStatus==MtkGaugeQuarantined) {
        Retain=TRUE;
        Status=MaliFault;
        goto Release;
    }
    if(GaugeStatus==MtkGaugeBusy)Status=PmicBusyLocal(MtkPmicBusySourceGauge,4U);
    else if(GaugeStatus==MtkGaugeTimeout)Status=MaliTimeout;
    else if(GaugeStatus==MtkGaugeInvalid)Status=MaliInvalid;
    else if(GaugeStatus!=MtkGaugeOk)
        Status=PmicBatteryCurrentContext.FirstFailure==MaliOk?MaliFault:PmicBatteryCurrentContext.FirstFailure;
    else Status=MaliOk;
    if(Status!=MaliOk)goto Release;

    Status=PmicBatteryAdcReadWithLease(Lease,MtkPmicBatteryAdcBifVoltage,&Bif,&Retain);
    if(Status!=MaliOk)goto Release;
    if(MtkGaugeBatteryTemperature(Thermistor,Bif,Current,&Sample)!=MtkGaugeOk) {
        Status=MaliInvalid;
        goto Release;
    }
Release:
    if(Retain) {
        InterlockedExchange(&PmicBatteryCurrentBusy,0);
        return Status;
    }
    ReleaseStatus=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(ReleaseStatus!=MaliOk) {
        PmicBatteryGaugeCore.Quarantined=1;
        PmicBatteryGaugeCore.Owned=1;
        InterlockedExchange(&PmicBatteryCurrentBusy,0);
        return MaliFault;
    }
    PmicBatteryCurrentContext.LeaseToken=0;
    if(Status==MaliOk)*DeciCelsius=Sample;
Exit:
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Status;
}

MALI_RESULT MtkSpmPmicPrmReadBatteryCurrentRaw(uint16_t *Raw) {
    static const MTK_GAUGE_IO Io={
        &PmicBatteryCurrentContext,PmicBatteryCurrentAcquire,
        PmicBatteryCurrentRelease,PmicBatteryCurrentRead16,PmicBatteryCurrentWrite16
    };
    uint16_t Sample=0;
    MTK_GAUGE_RESULT Status;
    MALI_RESULT Result;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Raw)return MaliInvalid;
    if(InterlockedCompareExchange(&PmicBatteryCurrentBusy,1,0)!=0)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,10U);
    Status=MtkGaugeReadCurrent(&PmicBatteryGaugeCore,&Io,&Sample);
    switch(Status) {
    case MtkGaugeOk: Result=MaliOk;break;
    case MtkGaugeInvalid: Result=MaliInvalid;break;
    case MtkGaugeBusy:
        Result=PmicBatteryCurrentContext.FirstFailure==MaliOk?PmicBusyLocal(MtkPmicBusySourceGauge,3U):PmicBatteryCurrentContext.FirstFailure;
        break;
    case MtkGaugeTimeout: Result=MaliTimeout;break;
    case MtkGaugeQuarantined: Result=MaliFault;break;
    default:
        Result=PmicBatteryCurrentContext.FirstFailure==MaliOk?MaliFault:PmicBatteryCurrentContext.FirstFailure;
        break;
    }
    if(Result==MaliOk)*Raw=Sample;
    InterlockedExchange(&PmicBatteryCurrentBusy,0);
    return Result;
}

/* MT6789 DT r-fg-value/car-tune-value are expanded x10 by the stock parser. */
MALI_RESULT MtkSpmPmicPrmReadBatteryCurrentStockUnits(int32_t *StockUnits) {
    uint16_t Raw=0;
    int32_t Sample=0;
    MALI_RESULT Status;
    if(!StockUnits)return MaliInvalid;
    Status=MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw);
    if(Status!=MaliOk)return Status;
    if(MtkGaugeConvertCurrent(Raw,MTK_GAUGE_CURRENT_SENSE_INTERNAL,
                              MTK_GAUGE_CURRENT_TUNE_INTERNAL,&Sample)!=MtkGaugeOk)
        return MaliInvalid;
    *StockUnits=Sample;
    return MaliOk;
}

/* Same call as before, plus a note of what made a snapshot answer Busy. */
MALI_RESULT MtkSpmPmicPrmReadBatterySnapshotSeed(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot,uint8_t *TemperatureInvalid,uint8_t *VoltageOnly,
    uint8_t *StoredSocPercent) {
    MTK_PMIC_BUSY_EVENT Event={MtkPmicBusySourceOther,MtkPmicBusyPhaseNone,0xffU,0xffU,0U};
    uint32_t Before=PmicBusyTrace.Total;
    MALI_RESULT Result=PmicBatterySnapshotSeedInner(Snapshot,TemperatureInvalid,VoltageOnly,StoredSocPercent);
    PmicBusyBump(&PmicBusyTrace.BatteryCalls);
    PmicBusyTrace.BatteryLastResult=(uint32_t)Result;
    if(Result!=MaliBusy)return Result;
    if(PmicBusyTrace.Total!=Before)Event=PmicBusyTrace.Last;
    else PmicBusyBump(&PmicBusyTrace.BatteryBusyUnattributed);
    if(PmicBusyTrace.BatteryBusy==0U)PmicBusyTrace.BatteryFirst=Event;
    PmicBusyTrace.BatteryLast=Event;
    PmicBusyBump(&PmicBusyTrace.BatteryBusy);
    return Result;
}
void MtkSpmPmicPrmReadBusyTrace(MTK_PMIC_BUSY_TRACE *Trace) {
    if(!Trace)return;
    *Trace=PmicBusyTrace;
    Trace->Magic=MTK_PMIC_BUSY_TRACE_MAGIC;
    Trace->Version=(uint16_t)MTK_PMIC_BUSY_TRACE_VERSION;
    Trace->Size=(uint16_t)sizeof(*Trace);
    Trace->ClientState=(uint32_t)PmicClientState;
    Trace->LockKept=PmicPrmLockKept?1U:0U;
}
