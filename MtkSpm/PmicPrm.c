/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PmicPrm.h"
#if defined(MTK_PMIC_PRM_HOST_TEST)
#include "PmicPrmHostShim.h"
#else
#include <ntddk.h>
#include <prminterface.h>
#endif
#include <Library/MtkPmicBroker.h>
#if !defined(MTK_PMIC_PRM_HOST_TEST) && !defined(ExGetPrmInterface)
#include "PrmSession.h"
#define ExGetPrmInterface MtkPrmScopedInterface
#endif

#include <Library/MtkGaugeCore.h>

/* Measure broker deadlines with the precise counter. The coarse clock can
 * report a whole tick after a short invocation. Tests substitute the clock
 * through PMIC_PRM_NOW. */
#ifdef PMIC_PRM_NOW
#define PmicNow() PMIC_PRM_NOW()
#else
static ULONGLONG PmicNow(void)
{
    ULONG64 Qpc;
    return KeQueryInterruptTimePrecise(&Qpc);
}
#endif
/* Polling the firmware broker inside one PRM session, at PASSIVE_LEVEL
 * only: about 1 ms of 10 us stalls, then 1 ms sleeps. A Begin the firmware
 * keeps answering Busy gets 100 ms: that covers its 50 ms takeover of a job
 * whose owner went away (MTK_PMIC_BROKER_STALE_US) and an RTC commit. An
 * accepted job gets 250 ms to its Ack. Past that it stays recorded as
 * outstanding (PmicOutstanding) and the next call resolves it first. */
#define PMIC_PRM_POLL_DELAY_US 10U
#define PMIC_PRM_SPIN_POLLS 100U
#define PMIC_PRM_SLEEP_100NS 10000LL
#define PMIC_PRM_BEGIN_LIMIT_100NS 1000000ULL
#define PMIC_PRM_JOB_LIMIT_100NS 2500000ULL
/* mtk-pmic-wrap.c pwrap_wait_for_state gives a WACS2 state 50 ms. */
#define PMIC_PRM_STATE_LIMIT_100NS 500000ULL
/* Calls that could not resolve an outstanding job before it is forgotten;
   the firmware finishes a job whose owner stays away by itself. */
#define PMIC_PRM_SETTLE_ATTEMPTS 16U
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
/* mt635x-auxadc.c and mt635x-efuse.c wait with regmap_read_poll_timeout: by
   time only, with one more look once the time is over. */
#define PMIC_AUXADC_POLL_TIMEOUT_100NS 320000U
#define PMIC_AUXADC_POLL_DELAY_US 26U
#define PMIC_OTP_POLL_TIMEOUT_100NS 300000U
#define PMIC_OTP_POLL_DELAY_US 13U
#define MTK_GAUGE_CURRENT_SENSE_INTERNAL 50U
#define MTK_GAUGE_CURRENT_TUNE_INTERNAL 1010U

typedef char PmicBrokerRequestIs64Bytes[(sizeof(MTK_PMIC_BROKER_REQUEST)==64)?1:-1];

static const GUID PmicHandlerGuid=MTK_PMIC_PRM_HANDLER_GUID;
/* The module lock is taken for each broker job (PrmSession.c), and the provider
   admits one call at a time (PmicMutex): nothing here locks. What outlives a
   call is only PmicOutstanding, the key tokens and the battery restore state. */

/* These tokens are local capability handles, not PMIC values. A call
   commits them after the matching firmware Ack. A job a call could not
   finish is resolved by a later call, which adopts what it did (PmicAdopt):
   the next request for a lease or snapshot gets it, and the Released/Acked
   tokens answer a retried release or acknowledgement that already happened. */
static uint64_t PmicKeyLeaseToken;
static uint64_t PmicKeySnapshotToken;
static uint64_t PmicKeySnapshotLeaseToken;
static uint32_t PmicKeySnapshotPacked;
static BOOLEAN PmicKeySnapshotAdopted;
static uint64_t PmicKeyReleasedToken;
static uint64_t PmicKeyAckedToken;
static uint32_t PmicKeyAckedPacked;
/* An accepted firmware job the call that began it could not see to its
   Ack. The next call Steps and Acks it as its owner before anything else.
   Probe: nothing was begun yet; Operation is to be begun with InputToken
   (a gauge lease to release, or a key lease grant that may have completed
   unseen). */
typedef struct {
    uint64_t Generation;   /* 0: nothing outstanding */
    uint64_t InputToken;
    uint32_t Address;      /* address the job reports */
    uint32_t PendingValue; /* value it reports while pending */
    uint16_t Version;
    uint16_t Operation;
    uint16_t Attempts;
    uint16_t Probe;
} PMIC_JOB;
typedef struct {
    uint32_t Result;       /* the job's final broker result */
    uint32_t Address;
    uint32_t Value;
    BOOLEAN Malformed;     /* a reply did not describe the job as expected */
} PMIC_JOB_END;
static PMIC_JOB PmicOutstanding;
static MTK_GAUGE_CORE PmicBatteryGaugeCore;
typedef struct {
    uint64_t LeaseToken;
    /* A failing sample can be followed by successful cleanup I/O. Keep
       the first transport error for result classification. */
    MALI_RESULT FirstFailure;
} PMIC_BATTERY_CURRENT_CONTEXT;
static PMIC_BATTERY_CURRENT_CONTEXT PmicBatteryCurrentContext;
static int PmicBatteryCurrentRead16(void *Context,uint16_t Address,uint16_t *Value);
static int PmicBatteryCurrentWrite16(void *Context,uint16_t Address,uint16_t Value);
/* Restores a battery call could not verify. Each stays pending, with the
   gauge lease that guards it (PmicBatteryRetainedLease), until a later
   battery call completes it (PmicBatteryRecover); battery calls refuse to
   sample only while something is pending. */
static BOOLEAN PmicBatteryBifRestoreFault;   /* BIF control: PmicBatteryBifSaved */
static BOOLEAN PmicBatteryTrimRestoreFault;  /* OTP read select and clock gates */
static uint16_t PmicBatteryBifSaved;
static BOOLEAN PmicBatteryOtpRestore;
static uint16_t PmicBatteryGateRestore[2];
static uint64_t PmicBatteryRetainedLease;
static MTK_GAUGE_VOLTAGE_TRIM PmicBatteryVoltageTrim;
static BOOLEAN PmicBatteryVoltageTrimValid;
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

static BOOLEAN PmicBrokerReadable(uint32_t Address) {
    return Address==0x28U || Address==0x1508U || Address==0x1520U || Address==0x1526U ||
           Address==0x1BC8U || Address==0x1BE2U || Address==0x1BE4U || Address==0x1BF4U;
}
static BOOLEAN PmicBrokerWritable(uint32_t Address) {
    return Address==0x1508U || Address==0x1526U || Address==0x1BC8U || Address==0x1BF4U;
}
static MALI_RESULT PmicPrmStatus(NTSTATUS Status) {
    switch(Status) {
    case STATUS_PRM_CONCURRENT_OPERATION:
    case STATUS_DEVICE_BUSY:return MaliBusy;
    case STATUS_PRM_INTERFACE_INACCESSIBLE:
    case STATUS_DEVICE_NOT_READY:return MaliOffline;
    case STATUS_PRM_HANDLER_NOT_FOUND:
    case STATUS_NOT_FOUND: /* The same from QueryHandler. */
    case STATUS_NOT_SUPPORTED:return MaliUnsupported;
    default:return MaliFault;
    }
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

/* An invocation that did not run leaves *Invoked FALSE: STATUS_DEVICE_BUSY
   (another caller stayed inside the module past the wait of PrmSession.c) or
   STATUS_DEVICE_NOT_READY (the interface closed). A failed Invoke status is
   ambiguous: the handler may already have accepted the request. */
static NTSTATUS PmicPrmInvoke(PRM_INTERFACE *Interface,
                              MTK_PMIC_BROKER_REQUEST *Request,
                              BOOLEAN *Invoked) {
    uint16_t Operation=Request->Operation;
    ULONG64 EfiStatus=MAXULONGLONG;
    NTSTATUS Status=Interface->InvokeHandler((GUID *)&PmicHandlerGuid,Request,0,&EfiStatus);
    *Invoked=Status!=STATUS_PRM_CONCURRENT_OPERATION && Status!=STATUS_PRM_INTERFACE_INACCESSIBLE;
    if(!*Invoked)return PmicBusyInvokeStatus(Operation,Status,Status==STATUS_PRM_CONCURRENT_OPERATION);
    return Status==STATUS_SUCCESS && EfiStatus==0?STATUS_SUCCESS:STATUS_UNSUCCESSFUL;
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
/* One broker call. STATUS_DEVICE_BUSY: it did not run (prm.sys or a clean
   wire Busy). STATUS_DATA_ERROR or STATUS_UNSUCCESSFUL with *Invoked: it
   ran, and its answer cannot be read. */
static NTSTATUS PmicV2Call(PRM_INTERFACE *Interface,
                           MTK_PMIC_BROKER_REQUEST *Request,
                           uint16_t Version,uint16_t Operation,uint64_t Generation,
                           uint32_t Address,uint32_t Value,
                           BOOLEAN *Invoked) {
    NTSTATUS Status=PmicPrmInvoke(Interface,Request,Invoked);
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
static BOOLEAN PmicRejection(uint32_t Result) {
    return Result==MtkPmicBrokerResultInvalid || Result==MtkPmicBrokerResultWrongState ||
           Result==MtkPmicBrokerResultStaleGeneration || Result==MtkPmicBrokerResultExhausted;
}
static BOOLEAN PmicJobGone(uint32_t Result) {
    return Result==MtkPmicBrokerResultStaleGeneration || Result==MtkPmicBrokerResultWrongState;
}
static void PmicWireInit(MTK_PMIC_BROKER_REQUEST *Request,uint16_t Version,
                         uint16_t Operation,uint64_t Generation) {
    RtlZeroMemory(Request,sizeof(*Request));
    Request->Size=sizeof(*Request);
    Request->Version=Version;
    Request->Operation=Operation;
    Request->Generation=Generation;
}
/* One pause between broker polls inside a session (PMIC_PRM_SPIN_POLLS).
   FALSE once Budget, measured from Started, is spent. */
static BOOLEAN PmicPollPause(ULONGLONG Started,uint32_t *Polls,ULONGLONG Budget) {
    LARGE_INTEGER Delay;
    if(PmicNow()-Started>=Budget)return FALSE;
    if((*Polls)++<PMIC_PRM_SPIN_POLLS) {
        KeStallExecutionProcessor(PMIC_PRM_POLL_DELAY_US);
        return TRUE;
    }
    Delay.QuadPart=-PMIC_PRM_SLEEP_100NS;
    return KeDelayExecutionThread(KernelMode,FALSE,&Delay)==STATUS_SUCCESS;
}
/* Asks the firmware to re-arm the deadline of the unfinished v1 job this
 * driver owns. Nothing is replayed: the job continues from its journal on
 * the next Step. Firmware without this operation answers Invalid. */
static BOOLEAN PmicPrmResume(PRM_INTERFACE *Interface,uint16_t Version,uint64_t Generation)
{
    MTK_PMIC_BROKER_REQUEST Request;
    BOOLEAN Invoked=FALSE;
    PmicWireInit(&Request,Version,MtkPmicBrokerResume,Generation);
    return (BOOLEAN)(PmicV2Call(Interface,&Request,Version,MtkPmicBrokerResume,
                                Generation,0,0,&Invoked)==STATUS_SUCCESS &&
                     Request.Result==MtkPmicBrokerResultInProgress &&
                     Request.State==MtkPmicBrokerStatePending &&
                     Request.Generation==Generation);
}

static void PmicOutstandingKeep(const PMIC_JOB *Job) {
    PmicOutstanding=*Job;
    PmicOutstanding.Attempts=0;
}
static void PmicOutstandingDrop(void) {
    RtlZeroMemory(&PmicOutstanding,sizeof(PmicOutstanding));
}
static void PmicProbeLater(uint16_t Version,uint16_t Operation,uint64_t Token,
                           uint32_t Address,uint32_t Value) {
    PMIC_JOB Probe;
    RtlZeroMemory(&Probe,sizeof(Probe));
    Probe.Generation=Token;
    Probe.InputToken=Token;
    Probe.Address=Address;
    Probe.PendingValue=Value;
    Probe.Version=Version;
    Probe.Operation=Operation;
    Probe.Probe=1;
    PmicOutstandingKeep(&Probe);
}
static void PmicKeyLeaseReleaseLater(uint64_t LeaseToken) {
    PmicProbeLater(MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerReleaseKeyLease,LeaseToken,
                   PMIC_KEY_IRQ_ENABLE_ADDRESS,PMIC_KEY_IRQ_ENABLE_MASK);
}
/* The outstanding job ended and its result is lost to this client. A key
   lease grant may have completed unseen (taken over, its reply pushed out
   by newer ones): release that lease rather than leave it without owner. */
static void PmicOutstandingGone(void) {
    PMIC_JOB Job=PmicOutstanding;
    PmicOutstandingDrop();
    if(!Job.Probe && Job.Version==MTK_PMIC_BROKER_VERSION_KEY_IRQ &&
       Job.Operation==MtkPmicBrokerAcquireKeyLease && Job.Generation!=PmicKeyLeaseToken)
        PmicKeyLeaseReleaseLater(Job.Generation);
}
static void PmicKeySnapshotClear(void) {
    PmicKeySnapshotToken=0;
    PmicKeySnapshotLeaseToken=0;
    PmicKeySnapshotPacked=0;
    PmicKeySnapshotAdopted=FALSE;
}
static void PmicKeyForget(uint64_t ReleasedToken) {
    PmicKeyLeaseToken=0;
    PmicKeySnapshotClear();
    PmicKeyReleasedToken=ReleasedToken;
    PmicKeyAckedToken=0;
}
/* What a finished job did, for a call that could not report it. The next
   request for the same thing gets it, and nothing the firmware granted is
   left without an owner. A captured key status is never acknowledged here:
   that would drop a key event. */
static void PmicAdopt(const PMIC_JOB *Job,const PMIC_JOB_END *End) {
    if(End->Result!=MtkPmicBrokerResultSuccess)return;
    if(Job->Version==MTK_PMIC_BROKER_VERSION_GAUGE &&
       Job->Operation==MtkPmicBrokerAcquireGaugeLease) {
        PmicProbeLater(MTK_PMIC_BROKER_VERSION_GAUGE,MtkPmicBrokerReleaseGaugeLease,
                       Job->Generation,0,0);
        return;
    }
    if(Job->Version!=MTK_PMIC_BROKER_VERSION_KEY_IRQ)return;
    switch(Job->Operation) {
    case MtkPmicBrokerAcquireKeyLease:
        if(PmicKeyLeaseToken || End->Address!=PMIC_KEY_IRQ_ENABLE_ADDRESS ||
           End->Value!=PMIC_KEY_IRQ_ENABLE_MASK) {
            if(PmicKeyLeaseToken!=Job->Generation)PmicKeyLeaseReleaseLater(Job->Generation);
            return;
        }
        PmicKeyForget(0);
        PmicKeyLeaseToken=Job->Generation;
        return;
    case MtkPmicBrokerBeginKeySnapshot:
        if(!Job->InputToken || Job->InputToken!=PmicKeyLeaseToken || PmicKeySnapshotToken ||
           End->Address!=PMIC_KEY_STATUS_ADDRESS)return;
        PmicKeySnapshotToken=Job->Generation;
        PmicKeySnapshotLeaseToken=Job->InputToken;
        PmicKeySnapshotPacked=End->Value;
        PmicKeySnapshotAdopted=TRUE;
        PmicKeyAckedToken=0;
        return;
    case MtkPmicBrokerReleaseKeyLease:
        if(!Job->InputToken || Job->InputToken!=PmicKeyLeaseToken)return;
        PmicKeyForget(Job->InputToken);
        return;
    case MtkPmicBrokerAckKeySnapshot:
        if(!Job->InputToken || Job->InputToken!=PmicKeySnapshotToken)return;
        PmicKeyAckedToken=PmicKeySnapshotToken;
        PmicKeyAckedPacked=PmicKeySnapshotPacked;
        PmicKeySnapshotClear();
        return;
    default:
        return;
    }
}

static MALI_RESULT PmicFaultResult(uint32_t Result) {
    return Result==MtkPmicBrokerResultTimeout?MaliTimeout:MaliFault;
}
/* Step an accepted job to its end and Ack it, as its owner, within 250 ms
   of acceptance. MaliOk: it ended Done (*End) and is acknowledged. A Fault
   is acknowledged at once, which closes it once WACS2 is idle; nothing is
   replayed. Resume (v1) re-arms the 10 ms deadline of firmware up to
   2026-12-22 until the stock 50 ms are over. A reply that cannot be read is
   asked again (Step and Ack are idempotent) and marks the job
   End->Malformed. What cannot be closed in time stays in PmicOutstanding
   for the next call, and this call fails: MaliTimeout when the job was
   still running. */
static MALI_RESULT PmicJobFinish(PRM_INTERFACE *Interface,const PMIC_JOB *Job,
                                 BOOLEAN Resume,BOOLEAN Done,PMIC_JOB_END *End) {
    MTK_PMIC_BROKER_REQUEST Request;
    ULONGLONG Started=PmicNow();
    uint32_t Polls=0,FaultResult=MtkPmicBrokerResultIoError;
    BOOLEAN Invoked=FALSE,Faulted=FALSE,Unclear;
    NTSTATUS Status;
    PmicOutstandingKeep(Job);
    while(!Done) {
        Unclear=FALSE;
        PmicWireInit(&Request,Job->Version,MtkPmicBrokerStep,Job->Generation);
        Status=PmicV2Call(Interface,&Request,Job->Version,MtkPmicBrokerStep,Job->Generation,0,0,&Invoked);
        if(Status==STATUS_SUCCESS && Request.Generation==Job->Generation &&
           Request.State==MtkPmicBrokerStatePending && Request.Result==MtkPmicBrokerResultInProgress) {
            if(Request.Address!=Job->Address || Request.Value!=Job->PendingValue)End->Malformed=TRUE;
        } else if(Status==STATUS_SUCCESS && Request.Generation==Job->Generation &&
                  Request.State==MtkPmicBrokerStateFault) {
            if(Resume && Request.Result==MtkPmicBrokerResultTimeout &&
               PmicNow()-Started<PMIC_PRM_STATE_LIMIT_100NS &&
               PmicPrmResume(Interface,Job->Version,Job->Generation))
                continue;
            Faulted=TRUE;
            FaultResult=Request.Result;
            break;
        } else if(Status==STATUS_SUCCESS && Request.Generation==Job->Generation &&
                  Request.State==MtkPmicBrokerStateDone) {
            /* Also the answer for a job the firmware finished after taking
               it over: the owner's late Step gets its result. */
            End->Result=Request.Result;
            End->Address=Request.Address;
            End->Value=Request.Value;
            Done=TRUE;
            break;
        } else if(Status==STATUS_SUCCESS && PmicJobGone(Request.Result)) {
            PmicOutstandingGone();
            return MaliFault;
        } else if(Status!=STATUS_DEVICE_BUSY) {
            if(!Invoked && Status!=STATUS_SUCCESS)return PmicPrmStatus(Status);
            Unclear=TRUE;
            End->Malformed=TRUE;
        }
        if(!PmicPollPause(Started,&Polls,PMIC_PRM_JOB_LIMIT_100NS))
            return Unclear?MaliFault:MaliTimeout;
    }
    for(;;) {
        Unclear=FALSE;
        PmicWireInit(&Request,Job->Version,MtkPmicBrokerAck,Job->Generation);
        Status=PmicV2Call(Interface,&Request,Job->Version,MtkPmicBrokerAck,Job->Generation,0,0,&Invoked);
        if(Status==STATUS_SUCCESS && Request.Result==MtkPmicBrokerResultSuccess &&
           Request.State==MtkPmicBrokerStateIdle)
            break;
        if(Status==STATUS_SUCCESS && PmicJobGone(Request.Result)) {
            /* Closed already, or an unacknowledged grant the firmware
               withdrew after 50 ms without its owner: nothing granted. */
            PmicOutstandingGone();
            if(Faulted)return PmicFaultResult(FaultResult);
            return Job->Operation==MtkPmicBrokerAcquireGaugeLease?PmicBusyFromResult(Request.Result):MaliFault;
        }
        if(Status!=STATUS_DEVICE_BUSY) {
            if(!Invoked && Status!=STATUS_SUCCESS)
                return Faulted?PmicFaultResult(FaultResult):PmicPrmStatus(Status);
            Unclear=TRUE;
            End->Malformed=TRUE;
        }
        if(!PmicPollPause(Started,&Polls,PMIC_PRM_JOB_LIMIT_100NS))
            return Faulted?PmicFaultResult(FaultResult):(Unclear?MaliFault:MaliTimeout);
    }
    PmicOutstandingDrop();
    if(Faulted)return PmicFaultResult(FaultResult);
    if(Request.Generation!=Job->Generation || Request.Address!=End->Address ||
       Request.Value!=End->Value)End->Malformed=TRUE;
    return MaliOk;
}
/* A Begin that ran but answered something this client cannot read: ask the
   firmware which job it holds (Query reads the journal without PMIC I/O).
   A job this call just began stays the firmware's current job until it is
   acknowledged or taken over, so the journal names it. */
static uint64_t PmicFindAccepted(PRM_INTERFACE *Interface,uint64_t InputToken,uint32_t Address) {
    MTK_PMIC_BROKER_REQUEST Request;
    ULONGLONG Started=PmicNow();
    uint32_t Polls=0;
    BOOLEAN Invoked=FALSE;
    NTSTATUS Status;
    for(;;) {
        PmicWireInit(&Request,MTK_PMIC_BROKER_VERSION,MtkPmicBrokerQuery,0);
        Status=PmicV2Call(Interface,&Request,MTK_PMIC_BROKER_VERSION,MtkPmicBrokerQuery,0,0,0,&Invoked);
        if(Status!=STATUS_DEVICE_BUSY)break;
        if(!PmicPollPause(Started,&Polls,PMIC_PRM_BEGIN_LIMIT_100NS))return 0;
    }
    if(Status!=STATUS_SUCCESS || Request.State==MtkPmicBrokerStateIdle ||
       Request.Generation<=InputToken || Request.Address!=Address)return 0;
    return Request.Generation;
}

/* Run one v2 job: Begin, then PmicJobFinish. The caller's token goes only
   on the Begin; Step and Ack use the job generation. A job that ends while
   this call fails is adopted (PmicAdopt). */
static MALI_RESULT PmicV2RunJobLocked(
    PRM_INTERFACE *Interface,uint16_t Version,uint16_t Operation,uint64_t InputToken,
    uint32_t ResponseAddress,uint32_t AcceptedValue,uint32_t FixedFinalValue,
    BOOLEAN FinalValueIsInput,uint64_t *JobGeneration,
    uint32_t *FinalValue,uint32_t *FinalResult) {
    MTK_PMIC_BROKER_REQUEST Request;
    PMIC_JOB Job;
    PMIC_JOB_END End;
    ULONGLONG Started=PmicNow();
    uint32_t Polls=0,BeginAddress=0,BeginValue=0;
    BOOLEAN Invoked=FALSE,Done=FALSE,Valid;
    NTSTATUS Status;
    MALI_RESULT Result;

    RtlZeroMemory(&Job,sizeof(Job));
    RtlZeroMemory(&End,sizeof(End));
    if((Version==MTK_PMIC_BROKER_VERSION_GAUGE || Version==MTK_PMIC_BROKER_VERSION_ACCDET ||
        Version==MTK_PMIC_BROKER_VERSION_ACCDET_TRIM ||
        Version==MTK_PMIC_BROKER_VERSION_ACCDET_STATE ||
        Version==MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG) &&
       (Operation==MtkPmicBrokerBeginGaugeRead ||
        Operation==MtkPmicBrokerBeginGaugeWrite)) {
        BeginAddress=ResponseAddress;
        BeginValue=AcceptedValue;
    }
    for(;;) {
        PmicWireInit(&Request,Version,Operation,InputToken);
        Request.Address=BeginAddress;
        Request.Value=BeginValue;
        Status=PmicV2Call(Interface,&Request,Version,Operation,InputToken,
            BeginAddress,BeginValue,&Invoked);
        if(Status!=STATUS_DEVICE_BUSY)break;
        if(!PmicPollPause(Started,&Polls,PMIC_PRM_BEGIN_LIMIT_100NS))return MaliBusy;
    }
    Job.InputToken=InputToken;
    Job.Address=ResponseAddress;
    Job.PendingValue=AcceptedValue;
    Job.Version=Version;
    Job.Operation=Operation;
    if(Status!=STATUS_SUCCESS && !Invoked)return PmicPrmStatus(Status);
    if(Status==STATUS_SUCCESS &&
       (Operation==MtkPmicBrokerReleaseKeyLease || Operation==MtkPmicBrokerAckKeySnapshot) &&
       Request.State==MtkPmicBrokerStateIdle && Request.Result==MtkPmicBrokerResultSuccess &&
       Request.Generation>InputToken && Request.Address==ResponseAddress &&
       Request.Value==FixedFinalValue) {
        /* Done before: the firmware replays a release or acknowledgement
           whose reply was lost. Nothing ran now. */
        *JobGeneration=Request.Generation;
        *FinalValue=Request.Value;
        *FinalResult=MtkPmicBrokerResultSuccess;
        return MaliOk;
    }
    if(Status==STATUS_SUCCESS && Request.Result==MtkPmicBrokerResultInProgress &&
       Request.State==MtkPmicBrokerStatePending && Request.Generation>InputToken &&
       Request.Address==ResponseAddress && Request.Value==AcceptedValue) {
        Job.Generation=Request.Generation;
    } else if(Status==STATUS_SUCCESS &&
              (Operation==MtkPmicBrokerReleaseKeyLease ||
               Operation==MtkPmicBrokerAcquireGaugeLease ||
               Operation==MtkPmicBrokerAckKeySnapshot) &&
              Request.Result==MtkPmicBrokerResultSuccess &&
              Request.State==MtkPmicBrokerStateDone && Request.Generation>InputToken &&
              Request.Address==ResponseAddress && Request.Value==FixedFinalValue) {
        /* Done without PMIC I/O (an immediate grant, a fully borrowed
           enable mask). It still owns a job until its Ack. */
        Job.Generation=Request.Generation;
        End.Result=Request.Result;
        End.Address=Request.Address;
        End.Value=Request.Value;
        Done=TRUE;
    } else if(Status==STATUS_SUCCESS && Request.State==MtkPmicBrokerStateIdle &&
              PmicRejection(Request.Result)) {
        return PmicV2Rejected(Request.Result);
    } else {
        /* Not the expected acceptance. Find the job it began, if any, so it
           is closed and what it did is adopted; this call fails. */
        Job.Generation=PmicFindAccepted(Interface,InputToken,ResponseAddress);
        if(!Job.Generation)return MaliFault;
        End.Malformed=TRUE;
    }
    Result=PmicJobFinish(Interface,&Job,FALSE,Done,&End);
    if(Result!=MaliOk)return Result;
    Valid=!End.Malformed && End.Address==ResponseAddress &&
        (End.Result==MtkPmicBrokerResultSuccess ||
         (Operation==MtkPmicBrokerAckKeySnapshot &&
          End.Result==MtkPmicBrokerResultSiblingPending) ||
         (Version==MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG &&
          Operation==MtkPmicBrokerBeginGaugeWrite &&
          (End.Result==MtkPmicBrokerResultInvalid ||
           End.Result==MtkPmicBrokerResultIoError))) &&
        (!FinalValueIsInput || End.Value==FixedFinalValue) &&
        ((Operation!=MtkPmicBrokerAcquireKeyLease &&
          Operation!=MtkPmicBrokerReleaseKeyLease) ||
         End.Value==PMIC_KEY_IRQ_ENABLE_MASK);
    if(!Valid) {
        PmicAdopt(&Job,&End);
        return End.Result==MtkPmicBrokerResultSuccess?MaliFault:PmicFaultResult(End.Result);
    }
    *JobGeneration=Job.Generation;
    *FinalValue=End.Value;
    *FinalResult=End.Result;
    return MaliOk;
}

/* One ReleaseGaugeLease; it is answered at once. MaliOk: released, now or
   before (the firmware replays a lost reply). MaliInvalid: not held. */
static MALI_RESULT PmicGaugeReleaseLocked(PRM_INTERFACE *Interface,uint64_t LeaseToken) {
    MTK_PMIC_BROKER_REQUEST Request;
    BOOLEAN Invoked=FALSE;
    NTSTATUS Status;
    PmicWireInit(&Request,MTK_PMIC_BROKER_VERSION_GAUGE,MtkPmicBrokerReleaseGaugeLease,LeaseToken);
    Status=PmicV2Call(Interface,&Request,MTK_PMIC_BROKER_VERSION_GAUGE,
        MtkPmicBrokerReleaseGaugeLease,LeaseToken,0,0,&Invoked);
    if(Status==STATUS_DEVICE_BUSY)return MaliBusy;
    if(Status!=STATUS_SUCCESS)return Invoked?MaliFault:PmicPrmStatus(Status);
    if(Request.State==MtkPmicBrokerStateIdle && PmicJobGone(Request.Result))return MaliInvalid;
    if(Request.State!=MtkPmicBrokerStateIdle ||
       Request.Result!=MtkPmicBrokerResultSuccess ||
       Request.Generation<LeaseToken || Request.Address || Request.Value)
        return MaliFault;
    return MaliOk;
}

static MALI_RESULT PmicSettleFailed(MALI_RESULT Result) {
    if(PmicOutstanding.Generation && ++PmicOutstanding.Attempts>=PMIC_PRM_SETTLE_ATTEMPTS)
        PmicOutstandingGone();
    return Result;
}
/* Resolve what an earlier call left (PmicOutstanding), as its owner, before
   this call starts anything: Step it to its end, Ack it (a Fault too) and
   adopt what it did, or begin a pending probe. Up to 100 ms. MaliOk once
   nothing is left; otherwise the record stays and this call starts nothing. */
static MALI_RESULT PmicSettleLocked(PRM_INTERFACE *Interface) {
    MTK_PMIC_BROKER_REQUEST Request;
    ULONGLONG Started=PmicNow();
    uint32_t Polls=0,Round;
    BOOLEAN Invoked=FALSE;
    NTSTATUS Status;
    for(Round=0;PmicOutstanding.Generation && Round<4U;++Round) {
        PMIC_JOB Job=PmicOutstanding;
        PMIC_JOB_END End;
        BOOLEAN Faulted=FALSE;
        MALI_RESULT Result;
        RtlZeroMemory(&End,sizeof(End));
        if(Job.Probe && Job.Operation==MtkPmicBrokerReleaseGaugeLease) {
            Result=PmicGaugeReleaseLocked(Interface,Job.InputToken);
            if(Result!=MaliOk && Result!=MaliInvalid)return PmicSettleFailed(Result);
            PmicOutstandingDrop();
            continue;
        }
        if(Job.Probe) {
            uint64_t Generation=0;
            uint32_t Value=0,Terminal=0;
            PmicOutstandingDrop();
            Result=PmicV2RunJobLocked(Interface,Job.Version,Job.Operation,Job.InputToken,
                Job.Address,Job.PendingValue,Job.PendingValue,TRUE,&Generation,&Value,&Terminal);
            /* Released, or nothing held under that token. */
            if(Result==MaliOk || Result==MaliInvalid)continue;
            if(PmicOutstanding.Generation)return Result;
            PmicOutstanding=Job;
            return PmicSettleFailed(Result);
        }
        for(;;) {
            BOOLEAN Unclear=FALSE;
            PmicWireInit(&Request,Job.Version,MtkPmicBrokerStep,Job.Generation);
            Status=PmicV2Call(Interface,&Request,Job.Version,MtkPmicBrokerStep,Job.Generation,0,0,&Invoked);
            if(Status==STATUS_SUCCESS && Request.Generation==Job.Generation &&
               Request.State==MtkPmicBrokerStateDone) {
                /* Done, by its owner or after a takeover (orphan reply). */
                End.Result=Request.Result;
                End.Address=Request.Address;
                End.Value=Request.Value;
                break;
            }
            if(Status==STATUS_SUCCESS && Request.Generation==Job.Generation &&
               Request.State==MtkPmicBrokerStateFault) {
                Faulted=TRUE;
                break;
            }
            if(Status==STATUS_SUCCESS && !(Request.Generation==Job.Generation &&
               Request.State==MtkPmicBrokerStatePending) && PmicJobGone(Request.Result))
                break;
            if(Status!=STATUS_SUCCESS && Status!=STATUS_DEVICE_BUSY) {
                if(!Invoked)return PmicSettleFailed(PmicPrmStatus(Status));
                Unclear=TRUE;
            } else if(Status==STATUS_SUCCESS && !(Request.Generation==Job.Generation &&
                      Request.State==MtkPmicBrokerStatePending &&
                      Request.Result==MtkPmicBrokerResultInProgress)) {
                Unclear=TRUE;
            }
            if(!PmicPollPause(Started,&Polls,PMIC_PRM_BEGIN_LIMIT_100NS))
                return PmicSettleFailed(Unclear?MaliFault:PmicBusyLocal(MtkPmicBusySourceLocalClient,3U));
        }
        if(!Faulted && !(Request.Generation==Job.Generation && Request.State==MtkPmicBrokerStateDone)) {
            PmicOutstandingGone();
            continue;
        }
        for(;;) {
            BOOLEAN Unclear=FALSE;
            PmicWireInit(&Request,Job.Version,MtkPmicBrokerAck,Job.Generation);
            Status=PmicV2Call(Interface,&Request,Job.Version,MtkPmicBrokerAck,Job.Generation,0,0,&Invoked);
            if(Status==STATUS_SUCCESS && (PmicJobGone(Request.Result) ||
               (Request.Result==MtkPmicBrokerResultSuccess && Request.State==MtkPmicBrokerStateIdle)))
                break;
            if(Status!=STATUS_DEVICE_BUSY) {
                if(!Invoked && Status!=STATUS_SUCCESS)return PmicSettleFailed(PmicPrmStatus(Status));
                Unclear=TRUE;
            }
            if(!PmicPollPause(Started,&Polls,PMIC_PRM_BEGIN_LIMIT_100NS))
                return PmicSettleFailed(Unclear?MaliFault:PmicBusyLocal(MtkPmicBusySourceLocalClient,3U));
        }
        if(PmicJobGone(Request.Result)) {
            /* Closed already, or a withdrawn immediate grant. */
            PmicOutstandingGone();
            continue;
        }
        PmicOutstandingDrop();
        if(!Faulted)PmicAdopt(&Job,&End);
    }
    return PmicOutstanding.Generation?PmicBusyLocal(MtkPmicBusySourceLocalClient,3U):MaliOk;
}

/* The PRM handler of this session, and what an earlier call left resolved. */
static MALI_RESULT PmicOpen(PRM_INTERFACE *Interface) {
    BOOLEAN Found=FALSE;
    NTSTATUS Status;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    Status=ExGetPrmInterface(PRM_INTERFACE_V1,Interface);
    if(Status==STATUS_SUCCESS)Status=Interface->QueryHandler((GUID *)&PmicHandlerGuid,&Found);
    if(Status!=STATUS_SUCCESS)return PmicPrmStatus(Status);
    return Found?PmicSettleLocked(Interface):MaliUnsupported;
}

/* v2 Query is deliberately no-MMIO. A well-formed Invalid+Idle response is
   the only accepted compatibility signal from a pre-v2 firmware broker; its
   cached address/value/generation are not treated as query results. The
   firmware answers it Busy like a Begin while an RTC or UFS call holds its
   lock (MtkUfsPrm.c MtkPmicPrmHandler), so it waits like one. */
static MALI_RESULT PmicV2QueryLocked(PRM_INTERFACE *Interface,uint16_t Version,
                                      uint32_t ExpectedFlags) {
    MTK_PMIC_BROKER_REQUEST Request;
    ULONGLONG Started=PmicNow();
    uint32_t Polls=0;
    BOOLEAN Invoked=FALSE;
    NTSTATUS Status;
    for(;;) {
        PmicWireInit(&Request,Version,MtkPmicBrokerQuery,0);
        Status=PmicPrmInvoke(Interface,&Request,&Invoked);
        if(Status==STATUS_SUCCESS && Request.Result==MtkPmicBrokerResultBusy)
            Status=PmicBusyWireStatus(MtkPmicBrokerQuery,&Request,
                PmicV2BusyUnchanged(&Request,Version,MtkPmicBrokerQuery,0,0,0));
        if(Status!=STATUS_DEVICE_BUSY)break;
        if(!PmicPollPause(Started,&Polls,PMIC_PRM_BEGIN_LIMIT_100NS))return MaliBusy;
    }
    if(Status!=STATUS_SUCCESS)return Invoked?MaliFault:PmicPrmStatus(Status);
    if(Request.Result==MtkPmicBrokerResultInvalid &&
       PmicV2HeaderValid(&Request,Version,MtkPmicBrokerQuery,0) &&
       Request.State==MtkPmicBrokerStateIdle)
        return MaliUnsupported;
    if(!PmicV2HeaderValid(&Request,Version,MtkPmicBrokerQuery,ExpectedFlags) ||
       Request.State!=MtkPmicBrokerStateIdle ||
       Request.Result!=MtkPmicBrokerResultSuccess || Request.Generation ||
       Request.Address || Request.Value)
        return MaliFault;
    return MaliOk;
}

/* One v1 register job; WriteValue is 0 for a read. */
static MALI_RESULT PmicBrokerTransaction(uint16_t Operation,uint32_t Address,
                                         uint16_t WriteValue,uint16_t *ReadValue) {
    PRM_INTERFACE Interface;
    MTK_PMIC_BROKER_REQUEST Request;
    PMIC_JOB Job;
    PMIC_JOB_END End;
    ULONGLONG Started;
    uint32_t Polls=0;
    BOOLEAN IsRead=Operation==MtkPmicBrokerBeginRead,Invoked=FALSE;
    NTSTATUS Status;
    MALI_RESULT Result;

    if(!PmicBrokerReadable(Address) || (IsRead?!ReadValue:!PmicBrokerWritable(Address)))return MaliInvalid;
    Result=PmicOpen(&Interface);
    if(Result!=MaliOk)return Result;

    RtlZeroMemory(&Job,sizeof(Job));
    RtlZeroMemory(&End,sizeof(End));
    Job.Version=MTK_PMIC_BROKER_VERSION;
    Job.Operation=Operation;
    Job.Address=Address;
    Job.PendingValue=WriteValue;
    Started=PmicNow();
    for(;;) {
        PmicWireInit(&Request,MTK_PMIC_BROKER_VERSION,Operation,0);
        Request.Address=Address;
        Request.Value=WriteValue;
        Status=PmicV2Call(&Interface,&Request,MTK_PMIC_BROKER_VERSION,Operation,0,
            Address,WriteValue,&Invoked);
        if(Status!=STATUS_DEVICE_BUSY)break;
        if(!PmicPollPause(Started,&Polls,PMIC_PRM_BEGIN_LIMIT_100NS))return MaliBusy;
    }
    if(Status!=STATUS_SUCCESS && !Invoked)return PmicPrmStatus(Status);
    if(Status==STATUS_SUCCESS && Request.Result==MtkPmicBrokerResultInProgress &&
       Request.State==MtkPmicBrokerStatePending && Request.Generation &&
       Request.Address==Address && Request.Value==WriteValue) {
        Job.Generation=Request.Generation;
    } else if(Status==STATUS_SUCCESS && Request.State==MtkPmicBrokerStateIdle &&
              Request.Result!=MtkPmicBrokerResultInProgress) {
        return MaliFault; /* refused: nothing was accepted */
    } else {
        Job.Generation=PmicFindAccepted(&Interface,0,Address);
        End.Malformed=TRUE;
        if(!Job.Generation)return MaliFault;
    }
    Result=PmicJobFinish(&Interface,&Job,TRUE,FALSE,&End);
    if(Result!=MaliOk)return Result;
    if(End.Malformed || End.Result!=MtkPmicBrokerResultSuccess || End.Address!=Address ||
       (IsRead?End.Value>UINT16_MAX:End.Value!=WriteValue))
        return End.Result==MtkPmicBrokerResultSuccess || End.Result==MtkPmicBrokerResultInvalid?
            MaliFault:PmicFaultResult(End.Result);
    if(IsRead)*ReadValue=(uint16_t)End.Value;
    return MaliOk;
}

MALI_RESULT MtkSpmPmicPrmSetModemBootRails(void)
{
    PRM_INTERFACE Interface;
    uint64_t Generation=0;
    uint32_t Value=0, FinalResult=0;
    MALI_RESULT Result=PmicOpen(&Interface);
    if(Result==MaliOk)
        Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_MODEM_BOOT_RAILS,
                                 MTK_PMIC_BROKER_CAP_MODEM_BOOT_RAILS);
    if(Result==MaliOk)
        Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_MODEM_BOOT_RAILS,
                                  MtkPmicBrokerBeginModemBootRails,0,0,0,0,TRUE,
                                  &Generation,&Value,&FinalResult);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmRead16(uint32_t Address,uint16_t *Value) {
    return PmicBrokerTransaction(MtkPmicBrokerBeginRead,Address,0,Value);
}
MALI_RESULT MtkSpmPmicPrmWrite16(uint32_t Address,uint16_t Value) {
    return PmicBrokerTransaction(MtkPmicBrokerBeginWrite,Address,Value,NULL);
}

static MALI_RESULT PmicKeyQuery(PRM_INTERFACE *Interface) {
    return PmicV2QueryLocked(Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,PMIC_KEY_IRQ_CAPABILITIES);
}
MALI_RESULT MtkSpmPmicPrmQueryKeyIrq(void) {
    PRM_INTERFACE Interface;
    MALI_RESULT Result=PmicOpen(&Interface);
    return Result==MaliOk?PmicKeyQuery(&Interface):Result;
}

MALI_RESULT MtkSpmPmicPrmAcquireKeyIrqLease(uint64_t *LeaseToken) {
    PRM_INTERFACE Interface;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!LeaseToken)return MaliInvalid;
    Result=PmicOpen(&Interface);
    if(Result!=MaliOk)return Result;
    if(PmicKeyLeaseToken) {
        /* MtkButtons is the only owner. It gets the lease that is still held,
           and the snapshot waiting on it, after a call that timed out and
           after a restart of the driver that could not release them. */
        PmicKeySnapshotAdopted=PmicKeySnapshotToken!=0;
        *LeaseToken=PmicKeyLeaseToken;
        return MaliOk;
    }
    Result=PmicKeyQuery(&Interface);
    if(Result==MaliOk)
        Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerAcquireKeyLease,0,
            PMIC_KEY_IRQ_ENABLE_ADDRESS,PMIC_KEY_IRQ_ENABLE_MASK,
            PMIC_KEY_IRQ_ENABLE_MASK,TRUE,&JobGeneration,&FinalValue,&FinalResult);
    if(Result!=MaliOk)return Result;
    PmicKeyForget(0);
    *LeaseToken=PmicKeyLeaseToken=JobGeneration;
    return MaliOk;
}

MALI_RESULT MtkSpmPmicPrmReleaseKeyIrqLease(uint64_t LeaseToken) {
    PRM_INTERFACE Interface;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!LeaseToken)return MaliInvalid;
    Result=PmicOpen(&Interface);
    if(Result!=MaliOk)return Result;
    /* A lease released for an earlier call that timed out answers its retry. */
    if(LeaseToken!=PmicKeyLeaseToken)return LeaseToken==PmicKeyReleasedToken?MaliOk:MaliInvalid;
    Result=PmicKeyQuery(&Interface);
    if(Result==MaliOk)
        Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerReleaseKeyLease,
            LeaseToken,PMIC_KEY_IRQ_ENABLE_ADDRESS,PMIC_KEY_IRQ_ENABLE_MASK,
            PMIC_KEY_IRQ_ENABLE_MASK,TRUE,&JobGeneration,&FinalValue,&FinalResult);
    /* Refused with no snapshot waiting: not held (MtkSpmPmicPrmReadKeyIrqSnapshot). */
    if(Result==MaliInvalid && !PmicKeySnapshotToken)Result=MaliOk;
    if(Result==MaliOk)PmicKeyForget(0);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadKeyIrqSnapshot(
    uint64_t LeaseToken,MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
    PRM_INTERFACE Interface;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!Snapshot || !LeaseToken)return MaliInvalid;
    Result=PmicOpen(&Interface);
    if(Result!=MaliOk)return Result;
    if(LeaseToken!=PmicKeyLeaseToken)return MaliInvalid;
    if(PmicKeySnapshotToken) {
        /* A snapshot adopted for an earlier call that timed out is handed to
           the next read on the same lease; one not yet acknowledged keeps
           others out. */
        if(!PmicKeySnapshotAdopted || PmicKeySnapshotLeaseToken!=LeaseToken)return MaliBusy;
    } else {
        Result=PmicKeyQuery(&Interface);
        if(Result==MaliOk)
            Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerBeginKeySnapshot,
                LeaseToken,PMIC_KEY_STATUS_ADDRESS,0,0,FALSE,
                &JobGeneration,&FinalValue,&FinalResult);
        /* The firmware restarted under this driver (S4, Fast Startup) and
           holds no lease: the next acquire gets a new one. */
        if(Result==MaliInvalid)PmicKeyForget(LeaseToken);
        if(Result!=MaliOk)return Result;
        PmicKeySnapshotToken=JobGeneration;
        PmicKeySnapshotLeaseToken=LeaseToken;
        PmicKeySnapshotPacked=FinalValue;
        PmicKeyAckedToken=0;
    }
    PmicKeySnapshotAdopted=FALSE;
    Snapshot->Generation=PmicKeySnapshotToken;
    Snapshot->GroupStatus=(uint16_t)(PmicKeySnapshotPacked>>16);
    Snapshot->TopStatus=(uint16_t)PmicKeySnapshotPacked;
    return MaliOk;
}

MALI_RESULT MtkSpmPmicPrmAckKeyIrqSnapshot(
    const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot) {
    PRM_INTERFACE Interface;
    uint64_t JobGeneration=0;
    uint32_t Packed,FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!Snapshot || !Snapshot->Generation)return MaliInvalid;
    Packed=((uint32_t)Snapshot->GroupStatus<<16)|Snapshot->TopStatus;
    Result=PmicOpen(&Interface);
    if(Result!=MaliOk)return Result;
    /* An acknowledgement done for an earlier call that timed out answers its
       retry; anything else must match the snapshot this client holds. */
    if(Snapshot->Generation==PmicKeyAckedToken && Packed==PmicKeyAckedPacked)return MaliOk;
    if(!PmicKeyLeaseToken || Snapshot->Generation!=PmicKeySnapshotToken ||
       PmicKeySnapshotLeaseToken!=PmicKeyLeaseToken || Packed!=PmicKeySnapshotPacked)return MaliInvalid;
    Result=PmicKeyQuery(&Interface);
    if(Result==MaliOk)
        Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_KEY_IRQ,MtkPmicBrokerAckKeySnapshot,
            Snapshot->Generation,PMIC_KEY_STATUS_ADDRESS,Packed,Packed,TRUE,
            &JobGeneration,&FinalValue,&FinalResult);
    /* Firmware up to 2026-12-22: not acknowledged, another PSC bit was set. */
    if(Result==MaliOk && FinalResult==MtkPmicBrokerResultSiblingPending)
        Result=PmicBusyFromResult(FinalResult);
    /* MaliInvalid: the firmware holds no such snapshot any more. */
    if(Result==MaliOk || Result==MaliInvalid)PmicKeySnapshotClear();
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

#define PMIC_GAUGE_CAPABILITIES (MTK_PMIC_BROKER_CAP_CONN_RAIL_LEASE|MTK_PMIC_BROKER_CAP_GAUGE_LEASE)

/* PmicOpen, then the firmware's gauge lease capability. */
static MALI_RESULT PmicGaugeOpen(PRM_INTERFACE *Interface) {
    MALI_RESULT Result=PmicOpen(Interface);
    return Result==MaliOk?PmicV2QueryLocked(Interface,MTK_PMIC_BROKER_VERSION_GAUGE,PMIC_GAUGE_CAPABILITIES):Result;
}
MALI_RESULT MtkSpmPmicPrmAcquireGaugeLease(uint64_t *LeaseToken) {
    PRM_INTERFACE Interface;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!LeaseToken)return MaliInvalid;
    Result=PmicGaugeOpen(&Interface);
    if(Result==MaliOk)
        Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
            MtkPmicBrokerAcquireGaugeLease,0,0,0,0,FALSE,&JobGeneration,
            &FinalValue,&FinalResult);
    if(Result!=MaliOk)return Result;
    if(FinalValue!=0U || FinalResult!=MtkPmicBrokerResultSuccess) {
        /* Granted in an unexpected form: give it back. */
        PmicProbeLater(MTK_PMIC_BROKER_VERSION_GAUGE,MtkPmicBrokerReleaseGaugeLease,JobGeneration,0,0);
        return MaliFault;
    }
    *LeaseToken=JobGeneration;
    return MaliOk;
}

/* MaliOk: released, now or by an earlier call whose reply was lost.
   MaliInvalid: the firmware holds no gauge lease under this token. */
MALI_RESULT MtkSpmPmicPrmReleaseGaugeLease(uint64_t LeaseToken) {
    PRM_INTERFACE Interface;
    ULONGLONG Started;
    uint32_t Polls=0;
    MALI_RESULT Result;
    if(!LeaseToken)return MaliInvalid;
    Result=PmicGaugeOpen(&Interface);
    if(Result!=MaliOk)return Result;
    Started=PmicNow();
    do Result=PmicGaugeReleaseLocked(&Interface,LeaseToken);
    while(Result==MaliBusy && PmicPollPause(Started,&Polls,PMIC_PRM_BEGIN_LIMIT_100NS));
    return Result;
}

MALI_RESULT MtkSpmPmicPrmGaugeRead16(
    uint64_t LeaseToken,uint32_t Address,uint16_t *Value) {
    PRM_INTERFACE Interface;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!LeaseToken || !Value || !PmicGaugeReadAddressAllowed(Address))return MaliInvalid;
    Result=PmicGaugeOpen(&Interface);
    if(Result==MaliOk)
        Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
            MtkPmicBrokerBeginGaugeRead,LeaseToken,Address,0,0,FALSE,
            &JobGeneration,&FinalValue,&FinalResult);
    if(Result!=MaliOk)return Result;
    if(FinalResult!=MtkPmicBrokerResultSuccess || FinalValue>0xFFFFU)return MaliFault;
    *Value=(uint16_t)FinalValue;
    return MaliOk;
}

MALI_RESULT MtkSpmPmicPrmGaugeWrite16(
    uint64_t LeaseToken,uint32_t Address,uint16_t Value) {
    PRM_INTERFACE Interface;
    uint64_t JobGeneration=0;
    uint32_t FinalValue=0,FinalResult=0;
    MALI_RESULT Result;
    if(!LeaseToken || !PmicGaugeWriteAllowed(Address,Value))return MaliInvalid;
    Result=PmicGaugeOpen(&Interface);
    if(Result==MaliOk)
        Result=PmicV2RunJobLocked(&Interface,MTK_PMIC_BROKER_VERSION_GAUGE,
            MtkPmicBrokerBeginGaugeWrite,LeaseToken,Address,Value,Value,TRUE,
            &JobGeneration,&FinalValue,&FinalResult);
    if(Result==MaliOk && (FinalResult!=MtkPmicBrokerResultSuccess || FinalValue!=Value))
        Result=MaliFault;
    return Result;
}

/* AUXADC channels of one battery sample. */
typedef enum {
    MtkPmicBatteryAdcVoltage,
    MtkPmicBatteryAdcTemperature,
    MtkPmicBatteryAdcChipTemperature,
    MtkPmicBatteryAdcBifVoltage
} MTK_PMIC_BATTERY_ADC_CHANNEL;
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

#define PMIC_SHORT_SETTLE_US 80U
#define PMIC_ADC_FAST_POLL_100NS 10000ULL
#define PMIC_ADC_SLEEP_US 1000U

#ifndef PMIC_ADC_SLEEP
static EXT_CALLBACK PmicAdcDelayDone;

static VOID PmicAdcDelayDone(PEX_TIMER Timer, PVOID Context) {
    UNREFERENCED_PARAMETER(Timer);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN PmicAdcSleep(ULONG Microseconds) {
    LARGE_INTEGER Interval = {.QuadPart = -(LONGLONG)Microseconds * 10};
    KEVENT Done;
    KeInitializeEvent(&Done, SynchronizationEvent, FALSE);
    PEX_TIMER Timer = ExAllocateTimer(PmicAdcDelayDone, &Done, EX_TIMER_HIGH_RESOLUTION);
    if (!Timer)
        return KeDelayExecutionThread(KernelMode, FALSE, &Interval) == STATUS_SUCCESS;
    (VOID)ExSetTimer(Timer, Interval.QuadPart, 0, NULL);
    NTSTATUS Status = KeWaitForSingleObject(&Done, Executive, KernelMode, FALSE, NULL);
    (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
    return Status == STATUS_SUCCESS;
}
#define PMIC_ADC_SLEEP PmicAdcSleep
#endif

/* Linux's mt635x ADC and efuse delays are in microseconds. A coarse thread
 * sleep for 13-80 us can hold the gauge lease for a whole scheduler tick.
 * Keep each stall short. Sleep on a precise timer for millisecond waits. */
static BOOLEAN PmicBatteryAdcDelay(ULONG Microseconds) {
    if (Microseconds > PMIC_SHORT_SETTLE_US) return PMIC_ADC_SLEEP(Microseconds);
    if (Microseconds > 40U) {
        KeStallExecutionProcessor(40U);
        Microseconds -= 40U;
    }
    if (Microseconds) KeStallExecutionProcessor(Microseconds);
    return TRUE;
}

/* Make the usual short conversion quick. A slow conversion or a stuck
 * ready bit yields the processor after the first millisecond rather than
 * spinning through the full 30/32 ms hardware deadline. */
static BOOLEAN PmicAdcPollPause(ULONGLONG Started, ULONG DelayUs) {
    return PmicBatteryAdcDelay(PmicNow()-Started < PMIC_ADC_FAST_POLL_100NS ?
        DelayUs : PMIC_ADC_SLEEP_US);
}

/* OTP reads gate these clocks off and turn them back on (set alias). */
static const struct {uint16_t Base,Mask,SetAlias,ClearAlias;} PmicClockGates[]={
    {0x012AU,0x0004U,0x012CU,0x012EU},
    {0x010CU,0x0010U,0x010EU,0x0110U}
};
#define PMIC_FG_CTRL_ADDRESS 0x0D0AU
#define PMIC_FG_LATCH_POLLS 1000U

/* Keep the gauge lease that guards a restore still to be done. */
static void PmicBatteryRetain(uint64_t Lease) {
    PmicBatteryRetainedLease=Lease;
    if(PmicBatteryCurrentContext.LeaseToken==Lease)PmicBatteryCurrentContext.LeaseToken=0;
}
/* A release that did not complete: keep the lease for the next call. */
static MALI_RESULT PmicBatteryReleaseFailed(uint64_t Lease,MALI_RESULT Release) {
    if(Release!=MaliInvalid)PmicBatteryRetain(Lease);
    else if(PmicBatteryCurrentContext.LeaseToken==Lease)PmicBatteryCurrentContext.LeaseToken=0;
    return MaliFault;
}
/* The stock post_gauge_update() (mt6358-gauge.c): set FG_SW_CLEAR, clear
   FG_SW_READ_PRE, wait for FG_LATCHDATA_ST to drop, clear FG_SW_CLEAR. Its
   failure there is reported and the next update simply runs again. */
static MALI_RESULT PmicBatteryGaugeCleanup(uint64_t Lease) {
    uint16_t Value=0;
    ULONG Poll;
    MALI_RESULT Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_FG_CTRL_ADDRESS,&Value);
    if(Status==MaliOk)
        Status=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_FG_CTRL_ADDRESS,(uint16_t)((Value&~9U)|8U));
    for(Poll=0;Status==MaliOk;++Poll) {
        Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_FG_CTRL_ADDRESS,&Value);
        if(Status!=MaliOk || !(Value&0x8000U))break;
        if(Poll>=PMIC_FG_LATCH_POLLS)Status=MaliTimeout;
    }
    if(Status==MaliOk)Status=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_FG_CTRL_ADDRESS,(uint16_t)(Value&~8U));
    if(Status==MaliOk)Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_FG_CTRL_ADDRESS,&Value);
    if(Status==MaliOk && (Value&0x8009U)!=0U)Status=PmicBusyRegister(3U,Value);
    return Status;
}
static MALI_RESULT PmicBatteryRestoreWithLease(uint64_t Lease) {
    uint16_t Value=0;
    ULONG Index;
    MALI_RESULT Status;
    if(PmicBatteryBifRestoreFault) {
        Status=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,PmicBatteryBifSaved);
        if(Status==MaliOk)Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,&Value);
        if(Status==MaliOk && ((Value^PmicBatteryBifSaved)&PMIC_AUXADC_BIF_DISABLE)!=0U)Status=MaliFault;
        if(Status!=MaliOk)return Status;
        PmicBatteryBifRestoreFault=FALSE;
    }
    if(PmicBatteryTrimRestoreFault) {
        if(PmicBatteryOtpRestore) {
            Status=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_OTP_READ_ENABLE,0U);
            if(Status==MaliOk)Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_ENABLE,&Value);
            if(Status==MaliOk && Value!=0U)Status=MaliFault;
            if(Status!=MaliOk)return Status;
            PmicBatteryOtpRestore=FALSE;
        }
        for(Index=0;Index<RTL_NUMBER_OF(PmicClockGates);Index++) {
            if(PmicBatteryGateRestore[Index]==0U)continue;
            Status=MtkSpmPmicPrmGaugeWrite16(Lease,PmicClockGates[Index].SetAlias,PmicClockGates[Index].Mask);
            if(Status==MaliOk)Status=MtkSpmPmicPrmGaugeRead16(Lease,PmicClockGates[Index].Base,&Value);
            if(Status==MaliOk && (Value&PmicClockGates[Index].Mask)!=PmicBatteryGateRestore[Index])
                Status=MaliFault;
            if(Status!=MaliOk)return Status;
            PmicBatteryGateRestore[Index]=0;
        }
        PmicBatteryTrimRestoreFault=FALSE;
    }
    if(PmicBatteryGaugeCore.Owned || PmicBatteryGaugeCore.Quarantined) {
        /* The gauge core stopped inside a current snapshot (a cleanup or
           lease release failed). Finish the stock cleanup, then start it
           again from its initial state. */
        Status=PmicBatteryGaugeCleanup(Lease);
        if(Status!=MaliOk)return Status;
        PmicBatteryGaugeCore.Owned=0;
        PmicBatteryGaugeCore.Quarantined=0;
    }
    return MaliOk;
}
/* Finish what an earlier battery call left: the restores it could not
   verify, a gauge snapshot it did not clean up, a lease it did not give
   back. Battery calls run this first and sample nothing until it is done. */
static MALI_RESULT PmicBatteryRecover(void) {
    MALI_RESULT Status;
    if(PmicBatteryCurrentContext.LeaseToken) {
        if(!PmicBatteryRetainedLease)PmicBatteryRetainedLease=PmicBatteryCurrentContext.LeaseToken;
        PmicBatteryCurrentContext.LeaseToken=0;
    }
    if(PmicBatteryBifRestoreFault || PmicBatteryTrimRestoreFault ||
       PmicBatteryGaugeCore.Owned || PmicBatteryGaugeCore.Quarantined) {
        for(ULONG Attempt=0;;++Attempt) {
            if(!PmicBatteryRetainedLease) {
                uint64_t Lease=0;
                Status=MtkSpmPmicPrmAcquireGaugeLease(&Lease);
                if(Status!=MaliOk)return Status;
                PmicBatteryRetainedLease=Lease;
            }
            Status=PmicBatteryRestoreWithLease(PmicBatteryRetainedLease);
            if(Status!=MaliInvalid || Attempt)break;
            /* The firmware refused the lease: its release may have run
               without an answer. Give it back and take a fresh one. */
            Status=MtkSpmPmicPrmReleaseGaugeLease(PmicBatteryRetainedLease);
            if(Status!=MaliOk && Status!=MaliInvalid)return Status;
            PmicBatteryRetainedLease=0;
        }
        if(Status!=MaliOk)return Status;
    }
    if(PmicBatteryRetainedLease) {
        Status=MtkSpmPmicPrmReleaseGaugeLease(PmicBatteryRetainedLease);
        if(Status!=MaliOk && Status!=MaliInvalid)return Status;
        PmicBatteryRetainedLease=0;
    }
    return MaliOk;
}

/* The gauge lease for one battery call, once nothing is pending. */
static MALI_RESULT PmicBatteryOpen(uint64_t *Lease) {
    MALI_RESULT Status=PmicBatteryRecover();
    return Status==MaliOk?MtkSpmPmicPrmAcquireGaugeLease(Lease):Status;
}

static MALI_RESULT PmicBatteryAdcReadWithLease(
    uint64_t Lease,MTK_PMIC_BATTERY_ADC_CHANNEL Channel,uint16_t *Sample,
    BOOLEAN *LeaseMustBeRetained) {
    uint16_t Request,Mask,Value=0,Raw=0,BifControl=0,BifVerify=0;
    uint32_t Address;
    ULONG ConversionUs;
    ULONGLONG Started;
    BOOLEAN BifRestoreNeeded=FALSE;
    MALI_RESULT Result,RestoreResult=MaliOk,VerifyResult=MaliOk;

    if(!Lease || !Sample || !LeaseMustBeRetained ||
       !PmicBatteryAdcParameters(Channel,&Request,&Address,&Mask,&ConversionUs))
        return MaliInvalid;
    *LeaseMustBeRetained=FALSE;
    if(Channel==MtkPmicBatteryAdcBifVoltage) {
        if(PmicBatteryBifRestoreFault)return MaliFault;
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
        BOOLEAN Expired=PmicNow()-Started>=PMIC_AUXADC_POLL_TIMEOUT_100NS;
        Result=MtkSpmPmicPrmGaugeRead16(Lease,Address,&Value);
        if(Result!=MaliOk)break;
        if(Value&PMIC_AUXADC_READY) {
            Raw=(uint16_t)(Value&Mask);
            break;
        }
        if(Expired)Result=MaliTimeout;
        else if(!PmicAdcPollPause(Started,PMIC_AUXADC_POLL_DELAY_US))Result=MaliFault;
    }
    if(BifRestoreNeeded) {
        RestoreResult=MtkSpmPmicPrmGaugeWrite16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,BifControl);
        VerifyResult=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_AUXADC_BIF_CONTROL_ADDRESS,&BifVerify);
        if(VerifyResult!=MaliOk ||
           ((BifVerify^BifControl)&PMIC_AUXADC_BIF_DISABLE)!=0U) {
            /* Pending until a later battery call puts it back. */
            PmicBatteryBifSaved=BifControl;
            PmicBatteryBifRestoreFault=TRUE;
            PmicBatteryRetain(Lease);
            *LeaseMustBeRetained=TRUE;
            return MaliFault;
        }
        if(Result==MaliOk && RestoreResult!=MaliOk)Result=RestoreResult;
    }
    if(Result==MaliOk)*Sample=Raw;
    return Result;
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
    for(;;) {
        BOOLEAN Expired=PmicNow()-Started>=PMIC_OTP_POLL_TIMEOUT_100NS;
        Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_BUSY,&Busy);
        if(Status!=MaliOk)return Status;
        if((Busy&1U)==0U)break;
        if(Expired)return MaliTimeout;
        if(!PmicAdcPollPause(Started,PMIC_OTP_POLL_DELAY_US))return MaliFault;
    }
    if(!PmicBatteryAdcDelay(30U))return MaliFault;
    Status=MtkSpmPmicPrmGaugeRead16(Lease,PMIC_OTP_READ_DATA,&Sample);
    if(Status==MaliOk)*FuseWord=Sample;
    return Status;
}

static MALI_RESULT PmicReadCellWithLease(
    uint64_t Lease,uint16_t First,uint16_t *Words,ULONG Count,BOOLEAN *LeaseMustBeRetained) {
#define ClockGates PmicClockGates
    uint16_t GateBits[RTL_NUMBER_OF(ClockGates)]={0};
    uint16_t Value=0,Trigger=0;
    BOOLEAN RestoreReadEnable=FALSE,RestoreFailed=FALSE;
    MALI_RESULT Status=MaliOk,WriteStatus,VerifyStatus;
    ULONG Index;
    if(!Lease || !Words || !LeaseMustBeRetained)return MaliInvalid;
    *LeaseMustBeRetained=FALSE;
    if(PmicBatteryTrimRestoreFault)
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
        if(VerifyStatus!=MaliOk || Value!=0U) {
            PmicBatteryOtpRestore=TRUE;
            RestoreFailed=TRUE;
        } else if(Status==MaliOk && WriteStatus!=MaliOk)Status=WriteStatus;
    }
    for(Index=0;Index<RTL_NUMBER_OF(ClockGates);Index++) {
        if(GateBits[Index]==0U)continue;
        WriteStatus=MtkSpmPmicPrmGaugeWrite16(Lease,ClockGates[Index].SetAlias,ClockGates[Index].Mask);
        VerifyStatus=MtkSpmPmicPrmGaugeRead16(Lease,ClockGates[Index].Base,&Value);
        if(VerifyStatus!=MaliOk ||
           (Value&ClockGates[Index].Mask)!=GateBits[Index]) {
            PmicBatteryGateRestore[Index]=GateBits[Index];
            RestoreFailed=TRUE;
        } else if(Status==MaliOk && WriteStatus!=MaliOk)Status=WriteStatus;
    }
    if(RestoreFailed) {
        /* Pending until a later battery call puts it back. */
        PmicBatteryTrimRestoreFault=TRUE;
        PmicBatteryRetain(Lease);
        *LeaseMustBeRetained=TRUE;
        return MaliFault;
    }
    return Status;
#undef ClockGates
}

static MALI_RESULT PmicBatteryReadVoltageTrimWithLease(
    uint64_t Lease,MTK_GAUGE_VOLTAGE_TRIM *Trim,BOOLEAN *LeaseMustBeRetained) {
    MTK_GAUGE_VOLTAGE_TRIM Sample={0};
    MALI_RESULT Status;
    if(!Lease || !Trim || !LeaseMustBeRetained)return MaliInvalid;
    *LeaseMustBeRetained=FALSE;
    if(PmicBatteryTrimRestoreFault)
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
    Status=PmicBatteryOpen(&Lease);
    if(Status!=MaliOk)return Status;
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
            BOOLEAN Expired=PmicNow()-Started>=PMIC_AUXADC_POLL_TIMEOUT_100NS;
            Status=MtkSpmPmicPrmGaugeRead16(Lease,Outputs[Site],&Value);
            if(Status!=MaliOk)break;
            if(Value&PMIC_AUXADC_READY) {Value&=0x0FFFU;break;}
            if(Expired) {Status=MaliTimeout;break;}
            if(!PmicAdcPollPause(Started,PMIC_AUXADC_POLL_DELAY_US)) {Status=MaliFault;break;}
        }
    }
Release:
    if(!Retain) {
        MALI_RESULT ReleaseStatus=MtkSpmPmicPrmReleaseGaugeLease(Lease);
        if(ReleaseStatus!=MaliOk)Status=PmicBatteryReleaseFailed(Lease,ReleaseStatus);
    }
    if(Status==MaliOk) {
        *Raw=Value;
        if(Trim)for(ULONG Index=0;Index<RTL_NUMBER_OF(Words);Index++)Trim[Index]=Words[Index];
    }
    return Status;
}

MALI_RESULT MtkSpmPmicPrmReadBatteryVoltageMv(uint16_t *Millivolts) {
    uint64_t Lease=0;
    MTK_GAUGE_VOLTAGE_TRIM Trim;
    uint16_t BatteryAdc=0,ChipAdc=0,Sample=0;
    BOOLEAN Retain=FALSE,TrimLoaded=FALSE;
    MALI_RESULT Status,ReleaseStatus;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Millivolts)return MaliInvalid;
    Status=PmicBatteryOpen(&Lease);
    if(Status!=MaliOk)return Status;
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
    if(Retain)return Status;
    ReleaseStatus=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(ReleaseStatus!=MaliOk)return PmicBatteryReleaseFailed(Lease,ReleaseStatus);
    if(TrimLoaded) {
        PmicBatteryVoltageTrim=Trim;
        PmicBatteryVoltageTrimValid=TRUE;
    }
    if(Status==MaliOk)*Millivolts=Sample;
    return Status;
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
    Status=PmicBatteryOpen(&Lease);
    if(Status!=MaliOk)return Status;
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
        /* Its cleanup failed: PmicBatteryRecover finishes it. */
        PmicBatteryRetain(Lease);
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
    if(Retain)return Status;
    ReleaseStatus=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(ReleaseStatus!=MaliOk)return PmicBatteryReleaseFailed(Lease,ReleaseStatus);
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
    return Status;
}

/* Probe the exact capability before touching a selector or trigger.
 * The v5 lease remains held through the entire read and restoration. */
static MALI_RESULT PmicAccdetJob(uint64_t Lease, PMIC_ACCDET_JOB Operation, uint16_t *Output) {
    PRM_INTERFACE Interface;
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
    MALI_RESULT Result=PmicOpen(&Interface);
    if(Result==MaliOk)Result=PmicV2QueryLocked(&Interface,Version,Capability);
    if(Result==MaliOk && Operation!=AccdetCheckTrim) {
        Result=PmicV2RunJobLocked(&Interface,Version,
            Write?MtkPmicBrokerBeginGaugeWrite:MtkPmicBrokerBeginGaugeRead,Lease,
            Address,Input,Input,Write,&Job,&Value,&Terminal);
        if(Result==MaliOk && (Terminal!=MtkPmicBrokerResultSuccess || Value>0xFFFFU))
            Result=MaliFault;
    }
    if(Result==MaliOk && !Write)*Output=(uint16_t)Value;
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadAccdetTrim(uint8_t *Trim) {
    uint64_t Lease=0;
    uint16_t Word=0;
    BOOLEAN Retain=FALSE;
    MALI_RESULT Result;
    if(!Trim || KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    Result=PmicBatteryOpen(&Lease);
    if(Result!=MaliOk)return Result;
    Result=PmicAccdetJob(Lease,AccdetCheckTrim,NULL);
    if(Result==MaliOk)
        Result=PmicReadCellWithLease(Lease,MTK_PMIC_ACCDET_TRIM_ROW,&Word,1,&Retain);
    if(Retain)return Result;
    {
        MALI_RESULT ReleaseResult=MtkSpmPmicPrmReleaseGaugeLease(Lease);
        if(ReleaseResult!=MaliOk)Result=PmicBatteryReleaseFailed(Lease,ReleaseResult);
    }
    if(Result==MaliOk)*Trim=(uint8_t)Word;
    return Result;
}

/* A step left outstanding (PmicOutstanding) ends the sequence: the next call
   resolves it before anything else runs. */
static MALI_RESULT PmicAccdetConfigStep(PRM_INTERFACE *Interface,uint64_t Lease,
    unsigned Index,MTK_PMIC_ACCDET_ACTION Action) {
    uint64_t Job=0;
    uint32_t Value=0,Terminal=0;
    MALI_RESULT Result;
    if(PmicOutstanding.Generation)return PmicBusyLocal(MtkPmicBusySourceLocalClient,3U);
    Result=PmicV2RunJobLocked(Interface,MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG,
        MtkPmicBrokerBeginGaugeWrite,Lease,MtkPmicAccdetProfile()[Index].Address,
        Action,Action,TRUE,&Job,&Value,&Terminal);
    return Result==MaliOk ? PmicBrokerResult(Terminal) : Result;
}

static MALI_RESULT PmicAccdetRestoreLocked(PRM_INTERFACE *Interface,uint64_t Lease) {
    MALI_RESULT Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetDisable);
    /* Stop the comparator before restoring clocks and bias. Restore CON1
       last, after all other fields are back to their inherited state. */
    if(Result!=MaliOk)return Result;
    MALI_RESULT FirstFailure=MaliOk;
    for(unsigned Index=MtkAccdetRegisterCount;Index!=0 && !PmicOutstanding.Generation;) {
        --Index;
        /* Keep the detector clock running and its interrupts disabled
           while a dependent field still needs to be restored. */
        if(FirstFailure!=MaliOk && Index<=MtkAccdetClockIndex)break;
        Result=PmicAccdetConfigStep(Interface,Lease,Index,MtkAccdetRestore);
        if(FirstFailure==MaliOk && Result!=MaliOk)FirstFailure=Result;
    }
    return FirstFailure;
}

static MALI_RESULT PmicAccdetEnableLocked(PRM_INTERFACE *Interface,uint64_t Lease,
                                         uint8_t *RestorePending) {
    MALI_RESULT Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetApply);
    /* A write that failed after it ran, or is still outstanding, may have
       landed: restore. */
    if(Result==MaliOk || Result==MaliFault || Result==MaliTimeout || PmicOutstanding.Generation)
        *RestorePending=1;
    for(unsigned Index=1;Result==MaliOk && Index<MtkAccdetBeforeInitCount;++Index)
        Result=PmicAccdetConfigStep(Interface,Lease,Index,MtkAccdetApply);
    if(Result==MaliOk)
        Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetAssertInit);
    if(Result==MaliOk && !PmicBatteryAdcDelay(2000))Result=MaliFault;
    if(Result==MaliOk)
        Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetClearInit);
    if(Result==MaliOk && !PmicBatteryAdcDelay(1000))Result=MaliFault;
    for(unsigned Index=MtkAccdetBeforeInitCount;Result==MaliOk && Index<MtkAccdetRegisterCount;++Index)
        Result=PmicAccdetConfigStep(Interface,Lease,Index,MtkAccdetApply);
    if(Result==MaliOk)
        Result=PmicAccdetConfigStep(Interface,Lease,MtkAccdetControlIndex,MtkAccdetEnable);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmConfigureAccdet(uint8_t Enable,uint8_t *RestorePending) {
    PRM_INTERFACE Interface;
    uint64_t Lease=0;
    MALI_RESULT Result;
    if(!RestorePending || Enable>1 || *RestorePending>1 ||
       KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    if(Enable && *RestorePending)return PmicBusyLocal(MtkPmicBusySourceLocalBattery,0x20U);
    if(!Enable && !*RestorePending)return MaliOk;
    Result=PmicBatteryOpen(&Lease);
    if(Result!=MaliOk)return Result;
    Result=PmicOpen(&Interface);
    if(Result==MaliOk)
        Result=PmicV2QueryLocked(&Interface,MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG,
                                MTK_PMIC_BROKER_CAP_ACCDET_CONFIG);
    if(Result==MaliOk) {
        if(Enable)Result=PmicAccdetEnableLocked(&Interface,Lease,RestorePending);
        if(*RestorePending && !PmicOutstanding.Generation && (!Enable || Result!=MaliOk)) {
            MALI_RESULT Restore=PmicAccdetRestoreLocked(&Interface,Lease);
            if(Restore==MaliOk)*RestorePending=0;
            else Result=Restore;
        }
    }
    {
        MALI_RESULT ReleaseResult=MtkSpmPmicPrmReleaseGaugeLease(Lease);
        if(ReleaseResult!=MaliOk)Result=PmicBatteryReleaseFailed(Lease,ReleaseResult);
    }
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadAccdetState(uint8_t *Ab) {
    uint64_t Lease=0;
    uint16_t Enable=0,Before=0,Memory=0,After=0;
    MALI_RESULT Result;
    if(!Ab || KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    Result=PmicBatteryOpen(&Lease);
    if(Result!=MaliOk)return Result;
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
    {
        MALI_RESULT ReleaseResult=MtkSpmPmicPrmReleaseGaugeLease(Lease);
        if(ReleaseResult!=MaliOk)Result=PmicBatteryReleaseFailed(Lease,ReleaseResult);
    }
    if(Result==MaliOk)*Ab=(uint8_t)((Memory>>6)&3U);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmReadAccdetMv(uint16_t *Millivolts) {
    uint64_t Lease=0;
    uint16_t Sample=0;
    ULONGLONG Started;
    MALI_RESULT Result;
    if(!Millivolts || KeGetCurrentIrql()!=PASSIVE_LEVEL)return MaliInvalid;
    Result=PmicBatteryOpen(&Lease);
    if(Result!=MaliOk)return Result;
    Result=PmicAccdetJob(Lease,AccdetTriggerAdc,NULL);
    /* Stock mt635x-auxadc: eight conversions, ten microseconds each. */
    if(Result==MaliOk && !PmicBatteryAdcDelay(80U))Result=MaliFault;
    Started=PmicNow();
    while(Result==MaliOk) {
        BOOLEAN Expired=PmicNow()-Started>=PMIC_AUXADC_POLL_TIMEOUT_100NS;
        Result=PmicAccdetJob(Lease,AccdetReadAdc,&Sample);
        if(Result!=MaliOk || (Sample&PMIC_AUXADC_READY))break;
        if(Expired)Result=MaliTimeout;
        else if(!PmicAdcPollPause(Started,PMIC_AUXADC_POLL_DELAY_US))Result=MaliFault;
    }
    {
        MALI_RESULT ReleaseResult=MtkSpmPmicPrmReleaseGaugeLease(Lease);
        if(ReleaseResult!=MaliOk)Result=PmicBatteryReleaseFailed(Lease,ReleaseResult);
    }
    if(Result==MaliOk)*Millivolts=(uint16_t)(((Sample&0x0FFFU)*1800U)>>12);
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
    /* A failed release stops the gauge core (Quarantined) with the lease
       still here; the next battery call finishes it (PmicBatteryRecover). */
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
    Status=PmicBatteryOpen(&Lease);
    if(Status!=MaliOk)return Status;
    PmicBatteryCurrentContext.LeaseToken=Lease;
    PmicBatteryCurrentContext.FirstFailure=MaliOk;

    Status=PmicBatteryAdcReadWithLease(Lease,MtkPmicBatteryAdcTemperature,&Thermistor,&Retain);
    if(Status!=MaliOk)goto Release;
    GaugeStatus=MtkGaugeReadCurrentInLease(&PmicBatteryGaugeCore,&Io,&Current);
    if(GaugeStatus==MtkGaugeQuarantined) {
        /* Its cleanup failed: PmicBatteryRecover finishes it. */
        PmicBatteryRetain(Lease);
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
    if(Retain)return Status;
    ReleaseStatus=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(ReleaseStatus!=MaliOk)return PmicBatteryReleaseFailed(Lease,ReleaseStatus);
    PmicBatteryCurrentContext.LeaseToken=0;
    if(Status==MaliOk)*DeciCelsius=Sample;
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
    Result=PmicBatteryRecover();
    if(Result!=MaliOk)return Result;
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

/* The snapshot, plus a note of what made it answer Busy. */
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
}
