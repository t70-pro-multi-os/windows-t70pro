/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#if defined(MTK_PMIC_PRM_HOST_TEST)
#include "PmicPrmHostShim.h"
#include <stdio.h>
#else
#include <ntddk.h>
#include <prminterface.h>
#endif
#include <Library/MtkPmicBroker.h>
#include "PmicPrm.h"

#if defined(MTK_PMIC_PRM_HOST_TEST)
#define TEST_TRACE(...) fprintf(stderr,__VA_ARGS__)
#else
#define TEST_TRACE(...) ((void)0)
#endif

volatile ULONG MtkSpmPmicPrmAssertionCount;
static ULONG Failure;
#define CHECK(X) do {++MtkSpmPmicPrmAssertionCount; \
    if(!(X)) {TEST_TRACE("check failed at line %d\n",__LINE__);if(!Failure)Failure=__LINE__;}} while(0)

static NTSTATUS TestGetPrmInterface(ULONG Version,PPRM_INTERFACE InterfaceOut);
static KIRQL TestCurrentIrql(void);
static ULONGLONG TestQueryInterruptTime(void);
static VOID TestStall(ULONG Microseconds);
static NTSTATUS TestDelayExecutionThread(KPROCESSOR_MODE WaitMode,BOOLEAN Alertable,PLARGE_INTEGER Interval);
#define ExGetPrmInterface TestGetPrmInterface
#define KeGetCurrentIrql TestCurrentIrql
#ifdef KeQueryInterruptTime
#undef KeQueryInterruptTime
#endif
#define KeQueryInterruptTime TestQueryInterruptTime
#define PMIC_PRM_NOW TestQueryInterruptTime
#define KeStallExecutionProcessor TestStall
#define KeDelayExecutionThread TestDelayExecutionThread
static BOOLEAN TestPreciseAdcSleep(ULONG Microseconds);
#define PMIC_ADC_SLEEP TestPreciseAdcSleep
#include "PmicPrm.c"
#include "../../Silicon/MediaTek/MediaTekPkg/Drivers/MtkUfsPrm/MtkPmicBroker.c"
#include "../../Silicon/MediaTek/MediaTekPkg/Library/StockPowerCoreLib/MtkGaugeCore.c"

static MTK_PMIC_BROKER Core;
static MTK_PMIC_BROKER_IO BrokerIo;
static PRM_INTERFACE MockInterface;
static uint16_t PmicRegisters[32768];
static ULONG Fsm,WriteData,Response,OtherOwned,CurrentIrql,ReadAddressCount,WriteCommandCount;
static ULONG AdcAutoReady,AdcRequestWrites,LastAdcRequest;
static uint16_t ThermistorAdcRaw,AccdetRaw,AccdetWord;
static ULONG RejectAccdetTrim,DetachDuringAb,RejectAccdetConfig,DropAccdetWrite;
static ULONG RejectAccdet;
/* Time a conversion or a fuse read takes, and time that passes behind the
   first look at a conversion (the caller was preempted), in 100 ns. */
static ULONGLONG AdcTakes,AdcReadyAt,OtpTakes,OtpReadyAt,LookDelay;
static ULONG AdcOutput;
static ULONG OtpStuckBusy,OtpTriggerCount,OtpRowCount,FailWriteCommandValue;
/* A PMIC write that reports success without landing, DropWriteCount times. */
static ULONG DropWriteAddress,DropWriteValue,DropWriteCount;
static uint16_t OtpFuseWords[4],OtpRows[6];
static uint32_t ReadAddresses[64],WriteCommandAddresses[64],WriteCommandValues[64];
static MTK_PMIC_BROKER_REQUEST LastInput[32],LastResponse[32];
static ULONG OperationCalls[32];
static ULONGLONG Time100ns;
static uint64_t TimeUs;
static ULONG GetCalls,QueryCalls,InvokeCalls,Stalls;
static ULONG Found,ForceBusy[32],OtherOwnedClearAfterStalls,ArmOtherOwnedAfterBegin;
static uint32_t BusyGaugeReadAddress;
static ULONG CorruptOperation,CorruptOnce,CorruptBusyOperation,CorruptBusyOnce;
static ULONG CorruptField,CorruptSkip;
static ULONG NonzeroEfiOperation,NonzeroEfiOnce;
static ULONG RejectV2QueryOnce;
/* Firmware up to 2026-12-22: another PSC bit refuses a key acknowledgement,
   and a WACS2 state gets 10 ms instead of 50 ms. */
static ULONG OldKeyAck,OldDeadline;
static ULONG FailWriteCommandAddress,RewriteAcceptedResultInvalid;
static ULONG InvokeStatusOperation,InvokeStatusOnce;
static NTSTATUS GetStatus,QueryStatus,InvokeStatus;
static uint64_t InvokeEfiStatus;
/* PRM answers that did not run, PrmRefuseStatus (the PRM interface closed,
   or another caller stayed inside the module past the wait of PrmSession.c),
   before a call reaches the model (0xffffffff: always); InvokeHandler only
   for PrmRefuseOperation. */
static ULONG PrmRefuseQuery,PrmRefuseInvoke;
static ULONG PrmRefuseOperation,PrmRefusals,Delays;
static NTSTATUS PrmRefuseStatus;
static LONGLONG LastDelay;
static const GUID ExpectedHandlerGuid=MTK_PMIC_PRM_HANDLER_GUID;
enum {CorruptSize=1,CorruptVersion,CorruptOperationField,CorruptFlags,CorruptState,
      CorruptGeneration,CorruptResult,CorruptAddress,CorruptValue,CorruptReserved0,CorruptReserved};
static BOOLEAN TestGuidMatch(LPGUID Guid) {
    if(!Guid || Guid->Data1!=ExpectedHandlerGuid.Data1 || Guid->Data2!=ExpectedHandlerGuid.Data2 ||
       Guid->Data3!=ExpectedHandlerGuid.Data3)return FALSE;
    for(ULONG I=0;I<8;I++)if(Guid->Data4[I]!=ExpectedHandlerGuid.Data4[I])return FALSE;
    return TRUE;
}

static void AdcConvert(ULONG Output,uint16_t Raw) {
    PmicRegisters[Output/2]=Raw;
    AdcOutput=Output;AdcReadyAt=Time100ns+AdcTakes;
}
static MTK_PMIC_BROKER_IO_STATUS TestPmicRead32(void *Context,uint32_t Offset,uint32_t *Value) {
    CHECK(Context==PmicRegisters && Value);
    if(!Value)return MtkPmicBrokerIoFailed;
    if(Offset==0) {*Value=1;return MtkPmicBrokerIoOk;}
    if(Offset==0x8a8) {*Value=WACS_INIT_DONE|(Fsm<<1);return MtkPmicBrokerIoOk;}
    if(Offset==0x894) {*Value=Response;return MtkPmicBrokerIoOk;}
    return MtkPmicBrokerIoFailed;
}
static MTK_PMIC_BROKER_IO_STATUS TestPmicWrite32(void *Context,uint32_t Offset,uint32_t Value) {
    CHECK(Context==PmicRegisters);
    CHECK(MtkPmicBrokerWacsWriteAllowed(&Core,Offset,Value));
    if(Offset==0x884) {WriteData=Value;return MtkPmicBrokerIoOk;}
    if(Offset==0x8a4) {
        if(Value!=1 || Fsm!=6)return MtkPmicBrokerIoFailed;
        Fsm=0;return MtkPmicBrokerIoOk;
    }
    if(Offset!=0x880)return MtkPmicBrokerIoFailed;
    uint32_t Address=Value&0xffffU;
    if(Value&0x20000000U) {
        if(WriteCommandCount<sizeof(WriteCommandAddresses)/sizeof(WriteCommandAddresses[0])) {
            WriteCommandAddresses[WriteCommandCount]=Address;
            WriteCommandValues[WriteCommandCount]=WriteData;
        }
        ++WriteCommandCount;
        if(DropWriteCount && Address==DropWriteAddress && WriteData==DropWriteValue)
            --DropWriteCount;
        else if(Address==0x91cU)
            PmicRegisters[Address/2]&=(uint16_t)~WriteData;
        else if(Address==0x110aU) {
            uint32_t Site=WriteData==0x100U?1U:(WriteData==0x200U?2U:3U);
            LastAdcRequest=WriteData;++AdcRequestWrites;
            AdcConvert(0x10d2U+Site*2U,(uint16_t)(0x600U+Site));
        }
        else if(Address==0x1108U) {
            LastAdcRequest=WriteData;++AdcRequestWrites;
            uint32_t Output=WriteData==1U?0x1088U:(WriteData==8U?0x108EU:(WriteData==16U?0x1090U:0x109EU));
            uint16_t Raw=WriteData==1U?0x1234U:(WriteData==8U?ThermistorAdcRaw:(WriteData==16U?0x09CDU:0x0B00U));
            if(WriteData==32U) {Output=0x1092U;Raw=AccdetRaw;}
            AdcConvert(Output,Raw);
            PmicRegisters[Address/2]=(uint16_t)WriteData;
        }
        else if(Address==0x012cU)
            PmicRegisters[0x012aU/2]|=(uint16_t)(WriteData&0x0004U);
        else if(Address==0x012eU)
            PmicRegisters[0x012aU/2]&=(uint16_t)~(WriteData&0x0004U);
        else if(Address==0x010eU)
            PmicRegisters[0x010cU/2]|=(uint16_t)(WriteData&0x0010U);
        else if(Address==0x0110U)
            PmicRegisters[0x010cU/2]&=(uint16_t)~(WriteData&0x0010U);
        else if(Address==0x038aU) {
            PmicRegisters[Address/2]=(uint16_t)WriteData;
            if(OtpRowCount<RTL_NUMBER_OF(OtpRows))OtpRows[OtpRowCount]=(uint16_t)WriteData;
            ++OtpRowCount;
        }
        else if(Address==0x039aU) {
            PmicRegisters[Address/2]=(uint16_t)WriteData;
            ++OtpTriggerCount;
            PmicRegisters[0x03a4U/2]=(uint16_t)(OtpStuckBusy || OtpTakes?1U:0U);
            OtpReadyAt=Time100ns+OtpTakes;
            if(!OtpStuckBusy) {
                uint16_t Row=PmicRegisters[0x038aU/2];
                uint32_t Index=Row>=0x50U?(Row-0x50U)/2U:RTL_NUMBER_OF(OtpFuseWords);
                PmicRegisters[0x03a2U/2]=Row==230U?AccdetWord:
                    (Index<RTL_NUMBER_OF(OtpFuseWords)?OtpFuseWords[Index]:Row);
            }
        }
        else if(Address==DropAccdetWrite) DropAccdetWrite=0;
        else if(Address==0x0d0aU && WriteData==1U)
            PmicRegisters[Address/2]=0x8001U;
        else if(Address==0x0d0aU && WriteData==0x8008U)
            PmicRegisters[Address/2]=8U;
        else
            PmicRegisters[Address/2]=(uint16_t)WriteData;
        if(Address==0x1508)PmicRegisters[0x1520/2]=(uint16_t)((PmicRegisters[0x1520/2]&~1U)|(WriteData&1U));
        if(Address==0x1bc8)PmicRegisters[0x1be4/2]=(uint16_t)((PmicRegisters[0x1be4/2]&~1U)|(WriteData&1U));
        if(Address==0x1bf4)PmicRegisters[0x1be2/2]=(uint16_t)((PmicRegisters[0x1be2/2]&~0x7f00U)|((WriteData&0x7fU)<<8));
        Fsm=0;
        if(FailWriteCommandAddress==Address &&
           (!FailWriteCommandValue || FailWriteCommandValue==WriteData)) {
            FailWriteCommandAddress=FailWriteCommandValue=0;
            return MtkPmicBrokerIoFailed;
        }
    } else {
        if(ReadAddressCount<sizeof(ReadAddresses)/sizeof(ReadAddresses[0]))
            ReadAddresses[ReadAddressCount]=Address;
        ++ReadAddressCount;
        if(Address==AdcOutput && AdcAutoReady && Time100ns>=AdcReadyAt)PmicRegisters[Address/2]|=0x8000U;
        if(Address==0x03a4U && OtpTakes && Time100ns>=OtpReadyAt)PmicRegisters[Address/2]=0;
        Response=PmicRegisters[Address/2];Fsm=6;
        if(Address==AdcOutput) {Time100ns+=LookDelay;LookDelay=0;}
    }
    return MtkPmicBrokerIoOk;
}
static uint64_t TestNowUs(void *Context) {CHECK(Context==PmicRegisters);return OldDeadline?TimeUs*5U:TimeUs;}

static BOOLEAN PrmRefuse(ULONG *Count) {
    if(!*Count)return FALSE;
    if(*Count!=0xffffffffU)--*Count;
    ++PrmRefusals;
    return TRUE;
}
/* MtkPrmScopedInterface: only inside a run, and without the lock members. */
static NTSTATUS TestGetPrmInterface(ULONG Version,PPRM_INTERFACE InterfaceOut) {
    ++GetCalls;
    if(Version!=PRM_INTERFACE_V1 || !InterfaceOut)return STATUS_INVALID_PARAMETER;
    if(GetStatus==STATUS_SUCCESS)*InterfaceOut=MockInterface;
    return GetStatus;
}
static NTSTATUS TestQueryHandler(LPGUID HandlerGuid,PBOOLEAN IsFound) {
    CHECK(TestGuidMatch(HandlerGuid) && IsFound);++QueryCalls;
    if(PrmRefuse(&PrmRefuseQuery))return PrmRefuseStatus;
    if(QueryStatus==STATUS_SUCCESS)*IsFound=(BOOLEAN)Found;
    return QueryStatus;
}
static NTSTATUS TestInvokeHandler(LPGUID HandlerGuid,PVOID ParameterBuffer,ULONG Reserved,PULONG64 EfiStatus) {
    CHECK(TestGuidMatch(HandlerGuid) && ParameterBuffer && Reserved==0 && EfiStatus);
    if(ParameterBuffer &&
       ((MTK_PMIC_BROKER_REQUEST *)ParameterBuffer)->Operation==PrmRefuseOperation &&
       PrmRefuse(&PrmRefuseInvoke))
        return PrmRefuseStatus;
    ++InvokeCalls;
    if(!ParameterBuffer || !EfiStatus)return STATUS_INVALID_PARAMETER;
    MTK_PMIC_BROKER_REQUEST *Request=ParameterBuffer,Input=*Request;
    if(Input.Operation<32U) {
        LastInput[Input.Operation]=Input;
        ++OperationCalls[Input.Operation];
    }
    *EfiStatus=0;
    if(ForceBusy[Input.Operation] ||
       (BusyGaugeReadAddress && Input.Operation==MtkPmicBrokerBeginGaugeRead &&
        Input.Address==BusyGaugeReadAddress)) {
        if(ForceBusy[Input.Operation])--ForceBusy[Input.Operation];
        Request->Result=MtkPmicBrokerResultBusy;
        if(CorruptBusyOnce && Input.Operation==CorruptBusyOperation) {
            CorruptBusyOnce=0;Request->Address^=2;
        }
        if(Input.Operation<32U)LastResponse[Input.Operation]=*Request;
        return STATUS_SUCCESS;
    }
    if(DetachDuringAb && Input.Version==MTK_PMIC_BROKER_VERSION_ACCDET_STATE &&
       Input.Operation==MtkPmicBrokerBeginGaugeRead && Input.Address==0x2524)
        PmicRegisters[0x2520/2]|=4U;
    if(RejectAccdetConfig && Input.Version==MTK_PMIC_BROKER_VERSION_ACCDET_CONFIG &&
       Input.Operation==MtkPmicBrokerQuery) {
        Request->State=Core.State;Request->Generation=Core.Generation;
        Request->Result=MtkPmicBrokerResultInvalid;
        return STATUS_SUCCESS;
    }
    if(RejectAccdetTrim && Input.Version==MTK_PMIC_BROKER_VERSION_ACCDET_TRIM &&
       Input.Operation==MtkPmicBrokerQuery) {
        Request->State=Core.State;Request->Generation=Core.Generation;
        Request->Result=MtkPmicBrokerResultInvalid;
        return STATUS_SUCCESS;
    }
    if(RejectAccdet && Input.Version==MTK_PMIC_BROKER_VERSION_ACCDET &&
       Input.Operation==MtkPmicBrokerQuery) {
        Request->State=Core.State;Request->Generation=Core.Generation;
        Request->Result=MtkPmicBrokerResultInvalid;
        return STATUS_SUCCESS;
    }
    if(RejectV2QueryOnce && Input.Operation==MtkPmicBrokerQuery &&
       Input.Version==MTK_PMIC_BROKER_VERSION_KEY_IRQ) {
        RejectV2QueryOnce=0;
        Request->State=Core.State;Request->Generation=Core.Generation;
        Request->Result=MtkPmicBrokerResultInvalid;
        Request->Address=Core.Address;Request->Value=Core.Value;
        LastResponse[Input.Operation]=*Request;
        return STATUS_SUCCESS;
    }
    if(OldKeyAck && Core.Operation==MtkPmicBrokerAckKeySnapshot &&
       Core.State==MtkPmicBrokerStatePending && (PmicRegisters[0x91c/2]&~5U)) {
        Core.KeySnapshotAckState=KeyAckNone;(void)Done(&Core,MtkPmicBrokerResultSiblingPending);
    }
    MTK_PMIC_BROKER_RESULT Result=MtkPmicBrokerHandle(&Core,&BrokerIo,(int)OtherOwned,Request);
    if(Result==MtkPmicBrokerResultBusy) {
        *Request=Input;Request->Result=MtkPmicBrokerResultBusy;
    }
    if(ArmOtherOwnedAfterBegin && Input.Operation==MtkPmicBrokerBeginRead &&
       Result==MtkPmicBrokerResultInProgress) {
        ArmOtherOwnedAfterBegin=0;OtherOwned=1;OtherOwnedClearAfterStalls=1;
    }
    if(RewriteAcceptedResultInvalid && Input.Operation==MtkPmicBrokerAcquireKeyLease) {
        RewriteAcceptedResultInvalid=0;
        Request->Result=MtkPmicBrokerResultInvalid;
    }
    if(CorruptOnce && Input.Operation==CorruptOperation && CorruptSkip) {
        --CorruptSkip;
    } else if(CorruptOnce && Input.Operation==CorruptOperation) {
        CorruptOnce=0;
        switch(CorruptField) {
        case CorruptSize:Request->Size++;break;
        case CorruptVersion:Request->Version++;break;
        case CorruptOperationField:Request->Operation++;break;
        case CorruptFlags:Request->Flags=1;break;
        case CorruptState:Request->State=0;break;
        case CorruptGeneration:Request->Generation^=1;break;
        case CorruptResult:Request->Result=MtkPmicBrokerResultSuccess;break;
        case CorruptAddress:Request->Address^=2;break;
        case CorruptValue:Request->Value^=1;break;
        case CorruptReserved0:Request->Reserved0=1;break;
        default:Request->Reserved[0]=1;break;
        }
    }
    if(NonzeroEfiOnce && Input.Operation==NonzeroEfiOperation) {
        NonzeroEfiOnce=0;*EfiStatus=InvokeEfiStatus?InvokeEfiStatus:1;
    }
    if(InvokeStatusOnce && Input.Operation==InvokeStatusOperation) {
        InvokeStatusOnce=0;return InvokeStatus;
    }
    if(Input.Operation<32U)LastResponse[Input.Operation]=*Request;
    return STATUS_SUCCESS;
}
static KIRQL TestCurrentIrql(void) {return (KIRQL)CurrentIrql;}
static ULONGLONG TestQueryInterruptTime(void) {return Time100ns;}
static ULONG FsmClearAfterStalls;
/* Clears a stuck WACS2 FSM once the model clock reaches this time. */
static uint64_t FsmClearAtUs;
static void TestClockAdvanced(void) {
    if(FsmClearAtUs && TimeUs>=FsmClearAtUs) {FsmClearAtUs=0;Fsm=0;}
}
static VOID TestStall(ULONG Microseconds) {
    CHECK(Microseconds && Microseconds<=40);++Stalls;
    if(FsmClearAfterStalls && (ULONG)Stalls>=FsmClearAfterStalls) {FsmClearAfterStalls=0;Fsm=0;}
    TimeUs+=Microseconds;Time100ns+=(ULONGLONG)Microseconds*10;
    TestClockAdvanced();
    if(OtherOwnedClearAfterStalls && Stalls>=OtherOwnedClearAfterStalls) {
        OtherOwned=0;OtherOwnedClearAfterStalls=0;
    }
}
static NTSTATUS TestDelayExecutionThread(KPROCESSOR_MODE WaitMode,BOOLEAN Alertable,PLARGE_INTEGER Interval) {
    CHECK(WaitMode==KernelMode && !Alertable && Interval && Interval->QuadPart<0);
    if(!Interval || Interval->QuadPart>=0)return STATUS_INVALID_PARAMETER;
    ++Delays;LastDelay=Interval->QuadPart;
    TimeUs+=(ULONGLONG)(-Interval->QuadPart)/10U;
    Time100ns+=(ULONGLONG)(-Interval->QuadPart);
    TestClockAdvanced();
    return STATUS_SUCCESS;
}

static BOOLEAN TestPreciseAdcSleep(ULONG Microseconds) {
    LARGE_INTEGER Interval = {.QuadPart = -(LONGLONG)Microseconds * 10};
    return TestDelayExecutionThread(KernelMode, FALSE, &Interval) == STATUS_SUCCESS;
}

static void Reset(void) {
    RtlZeroMemory(&Core,sizeof(Core));MtkPmicBrokerInitialize(&Core);
    RtlZeroMemory(PmicRegisters,sizeof(PmicRegisters));Fsm=WriteData=Response=OtherOwned=0;
    Time100ns=0;TimeUs=0;GetCalls=QueryCalls=InvokeCalls=Stalls=0;
    ReadAddressCount=WriteCommandCount=RejectV2QueryOnce=OldKeyAck=OldDeadline=0;
    RejectAccdet=AccdetRaw=0;AdcTakes=AdcReadyAt=OtpTakes=OtpReadyAt=LookDelay=AdcOutput=0;
    DetachDuringAb=RejectAccdetTrim=AccdetWord=RejectAccdetConfig=DropAccdetWrite=0;
    AdcAutoReady=1;AdcRequestWrites=LastAdcRequest=0;PmicBatteryBifRestoreFault=0;
    ThermistorAdcRaw=0x05ABU;
    PmicBatteryTrimRestoreFault=0;PmicBatteryVoltageTrimValid=FALSE;
    RtlZeroMemory(&PmicBatteryVoltageTrim,sizeof(PmicBatteryVoltageTrim));
    OtpStuckBusy=OtpTriggerCount=OtpRowCount=FailWriteCommandValue=0;
    FailWriteCommandAddress=0;
    OtpFuseWords[0]=0x0404U;OtpFuseWords[1]=0x0200U;
    OtpFuseWords[2]=0x0100U;OtpFuseWords[3]=0x1000U;
    RtlZeroMemory(OtpRows,sizeof(OtpRows));
    RtlZeroMemory(&PmicBatteryGaugeCore,sizeof(PmicBatteryGaugeCore));
    RtlZeroMemory(&PmicBatteryCurrentContext,sizeof(PmicBatteryCurrentContext));
    RtlZeroMemory(ReadAddresses,sizeof(ReadAddresses));
    RtlZeroMemory(WriteCommandAddresses,sizeof(WriteCommandAddresses));
    RtlZeroMemory(WriteCommandValues,sizeof(WriteCommandValues));
    RtlZeroMemory(LastInput,sizeof(LastInput));
    RtlZeroMemory(LastResponse,sizeof(LastResponse));
    RtlZeroMemory(OperationCalls,sizeof(OperationCalls));
    Found=1;RtlZeroMemory(ForceBusy,sizeof(ForceBusy));
    BusyGaugeReadAddress=0;
    OtherOwnedClearAfterStalls=ArmOtherOwnedAfterBegin=0;
    CorruptOperation=CorruptOnce=CorruptBusyOperation=CorruptBusyOnce=CorruptField=CorruptSkip=0;
    NonzeroEfiOperation=NonzeroEfiOnce=0;
    PmicKeyLeaseToken=PmicKeySnapshotToken=PmicKeySnapshotLeaseToken=0;
    PmicKeySnapshotPacked=0;PmicKeySnapshotAdopted=FALSE;
    PmicKeyReleasedToken=PmicKeyAckedToken=0;PmicKeyAckedPacked=0;
    RtlZeroMemory(&PmicOutstanding,sizeof(PmicOutstanding));
    PmicBatteryBifSaved=0;PmicBatteryOtpRestore=FALSE;PmicBatteryRetainedLease=0;
    RtlZeroMemory(PmicBatteryGateRestore,sizeof(PmicBatteryGateRestore));
    FsmClearAtUs=0;DropWriteAddress=DropWriteValue=DropWriteCount=0;
    InvokeStatusOperation=InvokeStatusOnce=0;InvokeEfiStatus=0;
    FailWriteCommandAddress=RewriteAcceptedResultInvalid=0;
    GetStatus=QueryStatus=InvokeStatus=STATUS_SUCCESS;
    PrmRefuseQuery=PrmRefuseInvoke=0;
    PrmRefuseOperation=0xffffffffU;PrmRefusals=Delays=0;LastDelay=0;
    PrmRefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
    CurrentIrql=PASSIVE_LEVEL;
    BrokerIo.Context=PmicRegisters;BrokerIo.Read32=TestPmicRead32;BrokerIo.Write32=TestPmicWrite32;BrokerIo.NowUs=TestNowUs;
    MockInterface.Version=PRM_INTERFACE_V1;MockInterface.InvokeHandler=TestInvokeHandler;
    MockInterface.QueryHandler=TestQueryHandler;
}
/* One AUXADC channel by itself, read as the battery calls read it. */
static MALI_RESULT TestAdcRaw(MTK_PMIC_BATTERY_ADC_CHANNEL Channel,uint16_t *Sample) {
    uint64_t Lease=0;
    uint16_t Raw=0;
    BOOLEAN Retain=FALSE;
    MALI_RESULT Release,Result=PmicBatteryOpen(&Lease);
    if(Result!=MaliOk)return Result;
    Result=PmicBatteryAdcReadWithLease(Lease,Channel,&Raw,&Retain);
    if(Retain)return Result;
    Release=MtkSpmPmicPrmReleaseGaugeLease(Lease);
    if(Release!=MaliOk)return PmicBatteryReleaseFailed(Lease,Release);
    if(Result==MaliOk)*Sample=Raw;
    return Result;
}
static void SuccessfulTransfers(void) {
    Reset();PmicRegisters[0x1520/2]=1;ForceBusy[MtkPmicBrokerBeginRead]=1;
    ForceBusy[MtkPmicBrokerStep]=1;ForceBusy[MtkPmicBrokerAck]=1;
    uint16_t Value=0xa55a;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==1);
    CHECK(GetCalls==1 && QueryCalls==1);
    CHECK(InvokeCalls>=7 && Stalls>=3 && !ForceBusy[MtkPmicBrokerBeginRead] &&
          !ForceBusy[MtkPmicBrokerStep] && !ForceBusy[MtkPmicBrokerAck] &&
          Core.State==MtkPmicBrokerStateIdle && Core.Generation==1);
    Reset();PmicRegisters[0x1526/2]=0x9b81;
    CHECK(MtkSpmPmicPrmWrite16(0x1526,0x9b85)==MaliOk && PmicRegisters[0x1526/2]==0x9b85);
    CHECK(QueryCalls==1 && Core.State==MtkPmicBrokerStateIdle);
}
static void PowerButtonReadOnly(void) {
    for(unsigned Raw=0;Raw<4;Raw++) {
        Reset();PmicRegisters[0x28/2]=(uint16_t)Raw;
        ForceBusy[MtkPmicBrokerBeginRead]=1;
        uint16_t Value=0xbeef;
        CHECK(MtkSpmPmicPrmRead16(0x28,&Value)==MaliOk && Value==Raw);
        CHECK(Core.Address==0x28 && Core.State==MtkPmicBrokerStateIdle);
        ULONG Gets=GetCalls,Invokes=InvokeCalls;
        CHECK(MtkSpmPmicPrmWrite16(0x28,0)==MaliInvalid &&
              MtkSpmPmicPrmWrite16(0x28,2)==MaliInvalid);
        CHECK(GetCalls==Gets && InvokeCalls==Invokes && PmicRegisters[0x28/2]==Raw);
        CHECK(MtkSpmPmicPrmRead16(0x26,&Value)==MaliInvalid &&
              MtkSpmPmicPrmRead16(0x2a,&Value)==MaliInvalid);
        CHECK(GetCalls==Gets && InvokeCalls==Invokes);
    }
}
/* A job kept out of the firmware past its budget. */
static void JobBudgets(void) {
    uint16_t Value=0xa55a;
    Reset();ForceBusy[MtkPmicBrokerBeginRead]=100000U;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliBusy && Value==0xa55a &&
          Core.State==MtkPmicBrokerStateIdle && Core.Generation==0 && !PmicOutstanding.Generation &&
          Time100ns>=PMIC_PRM_BEGIN_LIMIT_100NS);
    /* An accepted job not finished in 250 ms is recorded. */
    Reset();PmicRegisters[0x1520/2]=0x0102;
    ForceBusy[MtkPmicBrokerStep]=100000U;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliTimeout && Value==0xa55a &&
          Core.State==MtkPmicBrokerStatePending && PmicOutstanding.Generation==Core.Generation &&
          Stalls==PMIC_PRM_SPIN_POLLS && Delays>0 && LastDelay==-PMIC_PRM_SLEEP_100NS &&
          Time100ns>=PMIC_PRM_JOB_LIMIT_100NS && Time100ns<2*PMIC_PRM_JOB_LIMIT_100NS);
    /* The next call closes it first, then runs its own job. */
    ForceBusy[MtkPmicBrokerStep]=0;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x0102 &&
          Core.State==MtkPmicBrokerStateIdle && !PmicOutstanding.Generation);
    Reset();PmicRegisters[0x1520/2]=0x0304;Value=0xa55a;
    ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliTimeout && Value==0xa55a &&
          Core.State==MtkPmicBrokerStateDone && PmicOutstanding.Generation==Core.Generation);
    ForceBusy[MtkPmicBrokerAck]=0;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x0304 &&
          Core.State==MtkPmicBrokerStateIdle && Core.Generation==2 && !PmicOutstanding.Generation);
}
static void SharedBusyAndAddressPolicy(void) {
    Reset();PmicRegisters[0x1520/2]=0x34;OtherOwned=1;OtherOwnedClearAfterStalls=1;
    uint16_t Value=0xbeef;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x34 && !OtherOwned);
    CHECK(Stalls>=1 && Core.State==MtkPmicBrokerStateIdle);
    Reset();PmicRegisters[0x1520/2]=0x56;ArmOtherOwnedAfterBegin=1;Value=0xbeef;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x56 && !OtherOwned);
    CHECK(Stalls>=1 && Core.State==MtkPmicBrokerStateIdle);
    Reset();Value=0xbeef;ULONG Calls=GetCalls;
    CHECK(MtkSpmPmicPrmRead16(0x1540,&Value)==MaliInvalid && GetCalls==Calls && Value==0xbeef);
    CHECK(MtkSpmPmicPrmWrite16(0x1520,1)==MaliInvalid && GetCalls==Calls);
    CurrentIrql=DISPATCH_LEVEL;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliInvalid && GetCalls==Calls);
}
static void InterfaceFailures(void) {
    uint16_t Value;
    Reset();Value=0xa55a;GetStatus=STATUS_TIMEOUT;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && Value==0xa55a);
    Reset();QueryStatus=STATUS_TIMEOUT;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && QueryCalls==1);
    Reset();Found=0;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliUnsupported);
    /* QueryHandler of prm.sys answers STATUS_NOT_FOUND for an unknown handler. */
    static const NTSTATUS Missing[]={STATUS_NOT_FOUND,STATUS_PRM_HANDLER_NOT_FOUND};
    for(ULONG I=0;I<RTL_NUMBER_OF(Missing);I++) {
        Reset();Value=0xa55a;QueryStatus=Missing[I];
        CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliUnsupported && Value==0xa55a && !InvokeCalls);
    }
    /* An ambiguous Begin is found in the journal and closed; only this
       call fails. */
    Reset();NonzeroEfiOperation=MtkPmicBrokerBeginRead;NonzeroEfiOnce=1;Value=0xa55a;
    PmicRegisters[0x1520/2]=0x31;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && Value==0xa55a);
    CHECK(Core.State==MtkPmicBrokerStateIdle && OperationCalls[MtkPmicBrokerQuery]==1 && !PmicOutstanding.Generation);
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x31);
    static const NTSTATUS AmbiguousInvokeStatus[]={STATUS_DEVICE_BUSY,STATUS_RETRY,STATUS_TIMEOUT};
    for(ULONG I=0;I<sizeof(AmbiguousInvokeStatus)/sizeof(AmbiguousInvokeStatus[0]);I++) {
        Reset();InvokeStatusOperation=MtkPmicBrokerBeginRead;InvokeStatusOnce=1;
        InvokeStatus=AmbiguousInvokeStatus[I];Value=0xa55a;
        PmicRegisters[0x1520/2]=0x32;
        CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && Value==0xa55a);
        CHECK(Core.State==MtkPmicBrokerStateIdle && !PmicOutstanding.Generation);
        uint16_t RetryValue=0x5a5a;
        CHECK(MtkSpmPmicPrmRead16(0x1520,&RetryValue)==MaliOk && RetryValue==0x32);
    }
}
static MTK_PMIC_BROKER_RESULT TestBrokerCall(uint16_t Operation,uint64_t Generation,
                                             int Owned,MTK_PMIC_BROKER_REQUEST *Request) {
    RtlZeroMemory(Request,sizeof(*Request));
    Request->Size=sizeof(*Request);Request->Version=MTK_PMIC_BROKER_VERSION;
    Request->Operation=Operation;Request->Generation=Generation;
    return MtkPmicBrokerHandle(&Core,&BrokerIo,Owned,Request);
}
static void ResumeAfterSlowWrap(void) {
    MTK_PMIC_BROKER_REQUEST Request;
    MTK_PMIC_BROKER_RESULT Result=MtkPmicBrokerResultInProgress;
    uint16_t Value=0xa55a;
    unsigned Round;
    /* A wrapper that is slow but answers within the 50 ms of
       pwrap_wait_for_state. Only the old firmware's deadline needs a resume. */
    for(ULONG Old=2;Old-->0;) {
        Reset();OldDeadline=Old;PmicRegisters[0x1520/2]=0x1234;Fsm=2;Value=0xa55a;
        FsmClearAtUs=45000U;
        CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x1234);
        CHECK(OperationCalls[MtkPmicBrokerResume]==(Old?4U:0U) && FsmClearAtUs==0);
        CHECK(Core.Generation==1 && Core.State==MtkPmicBrokerStateIdle);
    }
    Value=0; /* The next transaction starts clean. */
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x1234);
    CHECK(Core.ResumeCount==0 && Core.Generation>1);
    /* A wrapper that never recovers faults after the 50 ms, the fault
       cannot close while WACS2 is busy, and the job stays recorded for the
       next call while the module is unlocked. */
    for(ULONG Old=2;Old-->0;) {
        Reset();OldDeadline=Old;PmicRegisters[0x1520/2]=0x1234;Fsm=2;Value=0xa55a;
        CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliTimeout && Value==0xa55a);
        CHECK(Core.State==MtkPmicBrokerStateFault && Core.ResumeCount==(Old?4U:0U));
        CHECK(OperationCalls[MtkPmicBrokerResume]==Core.ResumeCount &&
              PmicOutstanding.Generation==Core.Generation);
    }
    /* The broker's own bound, for older clients. */
    Core.ResumeCount=MTK_PMIC_BROKER_MAX_RESUMES;
    CHECK(TestBrokerCall(MtkPmicBrokerResume,0,0,&Request)==MtkPmicBrokerResultInvalid);
    CHECK(TestBrokerCall(MtkPmicBrokerResume,Core.Generation+1,0,&Request)==
          MtkPmicBrokerResultStaleGeneration);
    CHECK(TestBrokerCall(MtkPmicBrokerResume,Core.Generation,1,&Request)==
          MtkPmicBrokerResultBusy);
    CHECK(TestBrokerCall(MtkPmicBrokerResume,Core.Generation,0,&Request)==
          MtkPmicBrokerResultExhausted);
    CHECK(Core.State==MtkPmicBrokerStateFault &&
          Core.ResumeCount==MTK_PMIC_BROKER_MAX_RESUMES);
    /* The firmware deadline fault is the only fault that resumes. */
    TimeUs+=1;
    CHECK(TestBrokerCall(MtkPmicBrokerStep,Core.Generation,0,&Request)==
          MtkPmicBrokerResultTimeout);
    CHECK(Core.State==MtkPmicBrokerStateFault &&
          Core.FaultCause==(uint32_t)MtkPmicBrokerResultTimeout);
    Core.FaultCause=(uint32_t)MtkPmicBrokerResultIoError;
    CHECK(TestBrokerCall(MtkPmicBrokerResume,Core.Generation,0,&Request)==
          MtkPmicBrokerResultWrongState);
    Core.FaultCause=(uint32_t)MtkPmicBrokerResultTimeout;Core.ResumeCount=0;
    CHECK(TestBrokerCall(MtkPmicBrokerResume,Core.Generation,0,&Request)==
          MtkPmicBrokerResultInProgress);
    CHECK(Core.State==MtkPmicBrokerStatePending && Core.FaultCause==0 &&
          Core.ResumeCount==1);
    Fsm=0;
    for(Round=0;Round<256 && Result==MtkPmicBrokerResultInProgress;Round++)
        Result=TestBrokerCall(MtkPmicBrokerStep,Core.Generation,0,&Request);
    CHECK(Result!=MtkPmicBrokerResultInProgress &&
          Request.State==MtkPmicBrokerStateDone && Request.Value==0x1234);
    /* The client's next call acknowledges the finished job, then reads. */
    Value=0;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x1234 &&
          !PmicOutstanding.Generation && Core.State==MtkPmicBrokerStateIdle);
}
static void MalformedAndTimeout(void) {
    uint16_t Value;
    for(ULONG Field=CorruptSize;Field<=CorruptReserved;Field++) {
        Reset();CorruptOperation=MtkPmicBrokerBeginRead;CorruptOnce=1;CorruptField=Field;Value=0xa55a;
        CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && Value==0xa55a);
        CHECK(Core.State==MtkPmicBrokerStateIdle && !PmicOutstanding.Generation);
    }
    Reset();ForceBusy[MtkPmicBrokerBeginRead]=1;CorruptBusyOperation=MtkPmicBrokerBeginRead;
    CorruptBusyOnce=1;Value=0xa55a;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && Value==0xa55a);
    CHECK(Core.State==MtkPmicBrokerStateIdle && Core.Generation==0 && !PmicOutstanding.Generation);
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0);
    Reset();CorruptOperation=MtkPmicBrokerStep;CorruptOnce=1;PmicRegisters[0x1520/2]=0x1234;Value=0xa55a;
    CorruptField=CorruptReserved;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && Value==0xa55a);
    CHECK(Core.State==MtkPmicBrokerStateIdle &&
          !PmicOutstanding.Generation);
    Reset();CorruptOperation=MtkPmicBrokerAck;CorruptOnce=1;CorruptField=CorruptAddress;
    PmicRegisters[0x1520/2]=0x87;Value=0xa55a;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliFault && Value==0xa55a);
    CHECK(Core.State==MtkPmicBrokerStateIdle && !PmicOutstanding.Generation);
    Reset();Fsm=2; /* A stuck foreign WACS state is never cleared or replayed. */
    Value=0xa55a;PmicRegisters[0x1520/2]=0x77;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliTimeout && Value==0xa55a);
    CHECK(Core.Generation==1 && Core.State==MtkPmicBrokerStateFault &&
          PmicOutstanding.Generation==1);
    CHECK(Stalls<=PMIC_PRM_SPIN_POLLS && Delays>0 &&
          Time100ns<PMIC_PRM_JOB_LIMIT_100NS+2*PMIC_PRM_SLEEP_100NS);
    /* Once WACS2 is idle, the next call closes the fault, then reads. */
    Fsm=0;Value=0xa55a;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x77 &&
          Core.Generation==2 && !PmicOutstanding.Generation);
}

static void KeyIrqLeaseTransactions(void) {
    static const uint16_t Borrowed[]={0,1,4,5};
    MTK_PMIC_KEY_IRQ_SNAPSHOT Snapshot,Old;
    uint64_t Lease;
    ULONG Writes,Steps,Invokes;
    Reset();
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliOk && Core.Generation==0 &&
          ReadAddressCount==0 && WriteCommandCount==0 && LastResponse[MtkPmicBrokerQuery].Flags==3);
    /* The firmware lock held by an RTC or UFS call answers a Query Busy too:
       it waits like a Begin, 100 ms at most. */
    ForceBusy[MtkPmicBrokerQuery]=2;
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliOk && Stalls==2 && Core.Generation==0);
    ForceBusy[MtkPmicBrokerQuery]=100000U;Time100ns=0;
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliBusy && Core.Generation==0 &&
          Time100ns>=PMIC_PRM_BEGIN_LIMIT_100NS &&
          Time100ns<PMIC_PRM_BEGIN_LIMIT_100NS+2*PMIC_PRM_SLEEP_100NS);
    for(ULONG I=0;I<RTL_NUMBER_OF(Borrowed);++I) {
        Reset();PmicRegisters[0x910/2]=(uint16_t)(0x42U|Borrowed[I]);
        Lease=0xa55a;
        ForceBusy[MtkPmicBrokerAcquireKeyLease]=1;
        CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk &&
              Lease!=0 && Lease!=0xa55a &&
              PmicRegisters[0x910/2]==0x47 && Core.KeyLeaseToken==Lease &&
              PmicKeyLeaseToken==Lease);
        Invokes=InvokeCalls;
        uint64_t Other=0xbeef;
        CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Other)==MaliOk &&
              Other==Lease && InvokeCalls==Invokes);
        PmicRegisters[0x19e/2]=4;PmicRegisters[0x91c/2]=1;
        PmicRegisters[0x28/2]=2;
        CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk &&
              Snapshot.Generation>Lease && Snapshot.GroupStatus==1 &&
              Snapshot.TopStatus==2 && Core.KeySnapshotValid &&
              PmicKeySnapshotToken==Snapshot.Generation);
        Old=Snapshot;Invokes=InvokeCalls;Writes=WriteCommandCount;
        CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliBusy &&
              Snapshot.Generation==Old.Generation && InvokeCalls==Invokes);
        CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliInvalid &&
              PmicKeyLeaseToken==Lease && Core.KeySnapshotValid &&
              WriteCommandCount==Writes);
        /* A new release cause after capture must survive this press-only W1C. */
        PmicRegisters[0x91c/2]=5;
        CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk &&
              Core.KeySnapshotValid==0 && !PmicKeySnapshotToken &&
              PmicRegisters[0x91c/2]==4 && WriteCommandCount==Writes+1 &&
              WriteCommandAddresses[Writes]==0x91c && WriteCommandValues[Writes]==1);
        CHECK(LastInput[MtkPmicBrokerAckKeySnapshot].Generation==Old.Generation &&
              LastInput[MtkPmicBrokerAckKeySnapshot].Address==0 &&
              LastInput[MtkPmicBrokerAckKeySnapshot].Value==0);
        Invokes=InvokeCalls;
        CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Old)==MaliInvalid &&
              InvokeCalls==Invokes);
        CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk &&
              Snapshot.Generation>Old.Generation && Snapshot.GroupStatus==4);
        CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk &&
              PmicRegisters[0x91c/2]==0);
        PmicRegisters[0x910/2]|=0x80;Writes=WriteCommandCount;
        Steps=OperationCalls[MtkPmicBrokerStep];
        CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk &&
              PmicKeyLeaseToken==0 && Core.KeyLeaseState==0 &&
              PmicRegisters[0x910/2]==(uint16_t)(0xc2U|Borrowed[I]));
        CHECK(LastInput[MtkPmicBrokerReleaseKeyLease].Generation==Lease &&
              LastInput[MtkPmicBrokerReleaseKeyLease].Address==0 &&
              LastInput[MtkPmicBrokerReleaseKeyLease].Value==0);
        if(Borrowed[I]==5) {
            CHECK(WriteCommandCount==Writes &&
                  OperationCalls[MtkPmicBrokerStep]==Steps &&
                  LastResponse[MtkPmicBrokerReleaseKeyLease].State==
                    MtkPmicBrokerStateDone);
        } else CHECK(WriteCommandCount==Writes+1);
    }
}
static void KeyIrqSiblingAndLocalTokens(void) {
    uint64_t Lease=0;
    MTK_PMIC_KEY_IRQ_SNAPSHOT Snapshot,Bad;
    ULONG Invokes,Writes;
    Reset();
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk);
    PmicRegisters[0x19e/2]=4;PmicRegisters[0x91c/2]=5;PmicRegisters[0x28/2]=0x22;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk);
    Writes=WriteCommandCount;Invokes=InvokeCalls;
    Bad=Snapshot;Bad.TopStatus^=1;
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Bad)==MaliInvalid && InvokeCalls==Invokes);
    Bad=Snapshot;Bad.Generation++;
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Bad)==MaliInvalid && InvokeCalls==Invokes);
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease+1,&Bad)==MaliInvalid &&
          MtkSpmPmicPrmReleaseKeyIrqLease(Lease+1)==MaliInvalid && InvokeCalls==Invokes);
    /* The group's other bits are acknowledged with the keys. */
    PmicRegisters[0x91c/2]=0x8007;
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk &&
          WriteCommandCount==Writes+1 && PmicRegisters[0x91c/2]==0 &&
          !Core.KeySnapshotValid && PmicKeySnapshotToken==0);
    /* A snapshot without a key edge; a press after it waits for the next. */
    PmicRegisters[0x91c/2]=0x40;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk && Snapshot.GroupStatus==0x40);
    PmicRegisters[0x91c/2]=0x41;
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk &&
          WriteCommandCount==Writes+2 && PmicRegisters[0x91c/2]==1);
    OldKeyAck=1;Writes=WriteCommandCount;PmicRegisters[0x91c/2]=0x41;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk && Snapshot.GroupStatus==0x41);
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliBusy &&
          Core.KeySnapshotValid && PmicKeySnapshotToken==Snapshot.Generation &&
          Core.State==MtkPmicBrokerStateIdle &&
          WriteCommandCount==Writes && PmicRegisters[0x91c/2]==0x41 &&
          LastResponse[MtkPmicBrokerStep].Result==MtkPmicBrokerResultSiblingPending);
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliOk && Core.KeySnapshotValid);
    PmicRegisters[0x91c/2]=1;
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk &&
          WriteCommandCount==Writes+1 && PmicRegisters[0x91c/2]==0 &&
          !Core.KeySnapshotValid && PmicKeySnapshotToken==0);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk);
}
static void KeyIrqFailures(void) {
    uint64_t Lease;
    MTK_PMIC_KEY_IRQ_SNAPSHOT Snapshot;
    ULONG Invokes,Writes;
    Reset();uint16_t Previous=0;
    PmicRegisters[0x1520/2]=0x4321;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Previous)==MaliOk);
    RejectV2QueryOnce=1;
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliUnsupported &&
          Core.Generation==1);
    Reset();Lease=0xbeef;ForceBusy[MtkPmicBrokerAcquireKeyLease]=100000U;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliBusy &&
          Lease==0xbeef && Core.Generation==0 && ReadAddressCount==0 &&
          WriteCommandCount==0);
    Reset();Lease=0xbeef;ForceBusy[MtkPmicBrokerStep]=100000U;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliTimeout &&
          Lease==0xbeef && PmicKeyLeaseToken==0 &&
          Core.State==MtkPmicBrokerStatePending && PmicOutstanding.Generation==Core.Generation);
    /* The next call resolves the grant before its own work; whatever it
       became, client and firmware agree on the lease. */
    ForceBusy[MtkPmicBrokerStep]=0;
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliOk && !PmicOutstanding.Generation &&
          Core.State==MtkPmicBrokerStateIdle && PmicKeyLeaseToken==Core.KeyLeaseToken);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Core.KeyLeaseToken &&
          PmicKeyLeaseToken==Lease);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !Core.KeyLeaseToken);
    /* An unreadable acceptance: the call fails, the granted lease is adopted
       and handed to the next request without a new grant. */
    Reset();Lease=0xbeef;RewriteAcceptedResultInvalid=1;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliFault &&
          Lease==0xbeef && Core.State==MtkPmicBrokerStateIdle && !PmicOutstanding.Generation &&
          PmicKeyLeaseToken==Core.KeyLeaseToken);
    Invokes=InvokeCalls;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Core.KeyLeaseToken &&
          InvokeCalls==Invokes);
    for(ULONG Field=CorruptSize;Field<=CorruptReserved;Field++) {
        Reset();Lease=0xbeef;CorruptOperation=MtkPmicBrokerAcquireKeyLease;
        CorruptOnce=1;CorruptField=Field;
        CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliFault &&
              Lease==0xbeef && PmicKeyLeaseToken==Core.KeyLeaseToken && !PmicOutstanding.Generation &&
              Core.State==MtkPmicBrokerStateIdle);
    }
    Reset();Lease=0;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk);
    PmicRegisters[0x19e/2]=4;PmicRegisters[0x91c/2]=1;PmicRegisters[0x28/2]=2;
    Snapshot.Generation=0xdead;Snapshot.GroupStatus=0xbeef;Snapshot.TopStatus=0xa55a;
    /* A lost reply between the group and the top status read, or at the Ack:
       no half-filled snapshot. */
    CorruptOperation=MtkPmicBrokerAck;CorruptOnce=1;CorruptField=CorruptAddress;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliFault &&
          Snapshot.Generation==0xdead && Snapshot.GroupStatus==0xbeef &&
          Snapshot.TopStatus==0xa55a && Core.KeySnapshotValid &&
          PmicKeySnapshotToken==Core.KeySnapshotToken && PmicKeySnapshotAdopted);
    /* The captured status is handed to the next read, never acknowledged
       on its own: that would lose a key event. */
    Invokes=InvokeCalls;Writes=WriteCommandCount;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk &&
          Snapshot.Generation==Core.KeySnapshotToken && Snapshot.GroupStatus==1 &&
          Snapshot.TopStatus==2 && InvokeCalls==Invokes && WriteCommandCount==Writes);
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliBusy && InvokeCalls==Invokes);
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk && !Core.KeySnapshotValid &&
          PmicKeySnapshotToken==0);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !Core.KeyLeaseToken);
    Reset();Lease=0;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk);
    PmicRegisters[0x19e/2]=4;PmicRegisters[0x91c/2]=5;PmicRegisters[0x28/2]=2;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk);
    FailWriteCommandAddress=0x91c;Writes=WriteCommandCount;
    /* The W1C may have been sent: the fault is closed at once and counts
       as sent; the retried acknowledgement gets the cached answer. */
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliFault &&
          PmicRegisters[0x91c/2]==0 && WriteCommandCount==Writes+1 &&
          Core.State==MtkPmicBrokerStateIdle && !Core.KeySnapshotValid &&
          PmicKeySnapshotToken==Snapshot.Generation &&
          !PmicOutstanding.Generation);
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk && PmicKeySnapshotToken==0 &&
          WriteCommandCount==Writes+1);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !Core.KeyLeaseToken &&
          PmicKeyLeaseToken==0);
    Reset();Lease=0;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk);
    Writes=WriteCommandCount;FailWriteCommandAddress=0x910;
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliFault &&
          PmicRegisters[0x910/2]==0 && WriteCommandCount==Writes+1 &&
          PmicKeyLeaseToken==Lease && Core.KeyLeaseToken==Lease &&
          Core.State==MtkPmicBrokerStateIdle &&
          !PmicOutstanding.Generation);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && PmicKeyLeaseToken==0 &&
          !Core.KeyLeaseToken);
    Reset();CurrentIrql=DISPATCH_LEVEL;Lease=0xbeef;
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliInvalid &&
          MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliInvalid &&
          Lease==0xbeef && !GetCalls);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(NULL)==MaliInvalid &&
          MtkSpmPmicPrmReadKeyIrqSnapshot(1,NULL)==MaliInvalid &&
          MtkSpmPmicPrmAckKeyIrqSnapshot(NULL)==MaliInvalid);
}

/* S4 and Fast Startup keep this driver's memory, while the firmware starts
   again without a lease and numbers its jobs from 1. */
static void KeyIrqFirmwareRestart(void) {
    MTK_PMIC_KEY_IRQ_SNAPSHOT Snapshot,Next;
    uint64_t Lease=0,Old;
    ULONG Invokes;
    Reset();
    PmicRegisters[0x19e/2]=4;PmicRegisters[0x91c/2]=1;PmicRegisters[0x28/2]=2;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk);
    MtkPmicBrokerInitialize(&Core);
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliInvalid && !PmicKeyLeaseToken);
    /* Its owner gives it back or just asks for a new one. */
    Invokes=InvokeCalls;
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && InvokeCalls==Invokes);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Core.KeyLeaseToken);
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk && Snapshot.GroupStatus==1);

    /* With a snapshot waiting: its refused acknowledgement ends it, and the
       release then finds nothing held. */
    MtkPmicBrokerInitialize(&Core);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliInvalid && PmicKeyLeaseToken==Lease);
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliInvalid && !PmicKeySnapshotToken &&
          PmicKeyLeaseToken==Lease && PmicRegisters[0x91c/2]==1);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !PmicKeyLeaseToken);

    /* The owner was restarted and could not release its lease and snapshot:
       it gets both again, and a new lease if the firmware restarted too. */
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk &&
          MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk);
    Old=Lease;Lease=0;Invokes=InvokeCalls;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Old &&
          MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Next)==MaliOk && InvokeCalls==Invokes &&
          Next.Generation==Snapshot.Generation && Next.GroupStatus==1 && Next.TopStatus==2);
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Next)==MaliBusy);
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Next)==MaliOk && !PmicRegisters[0x91c/2]);
    MtkPmicBrokerInitialize(&Core);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk &&
          MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliInvalid &&
          MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Core.KeyLeaseToken);

    /* A grant that was not yet acknowledged is gone with the firmware. */
    Reset();ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliTimeout && PmicOutstanding.Generation);
    ForceBusy[MtkPmicBrokerAck]=0;MtkPmicBrokerInitialize(&Core);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Core.KeyLeaseToken &&
          !PmicOutstanding.Generation);
}

static int GaugeAcquire(void *Context) {
    uint64_t *Lease=(uint64_t *)Context;
    MALI_RESULT Result=MtkSpmPmicPrmAcquireGaugeLease(Lease);
    if(Result!=MaliOk)
        TEST_TRACE("GaugeAcquire=%u lease=%llu brokerResult=%u state=%u gen=%llu get=%u query=%u invoke=%u\n",
            (unsigned)Result,(unsigned long long)*Lease,Core.FinalResult,Core.State,
            (unsigned long long)Core.Generation,GetCalls,QueryCalls,InvokeCalls);
    return Result==MaliOk;
}
static int GaugeRelease(void *Context) {
    uint64_t *Lease=(uint64_t *)Context;
    if(MtkSpmPmicPrmReleaseGaugeLease(*Lease)!=MaliOk)return 0;
    *Lease=0;
    return 1;
}
static int GaugeRead(void *Context,uint16_t Address,uint16_t *Value) {
    MALI_RESULT Result=MtkSpmPmicPrmGaugeRead16(*(uint64_t *)Context,Address,Value);
    if(Result!=MaliOk)TEST_TRACE("GaugeRead addr=%04x result=%u lease=%llu state=%u op=%u final=%u input=%u/%u/%u/%llu response=%u/%u/%u/%llu/%x/%x\n",
        Address,(unsigned)Result,(unsigned long long)*(uint64_t *)Context,Core.State,
        Core.Operation,Core.FinalResult,
        LastInput[MtkPmicBrokerBeginGaugeRead].Version,LastInput[MtkPmicBrokerBeginGaugeRead].Operation,
        LastInput[MtkPmicBrokerBeginGaugeRead].Address,(unsigned long long)LastInput[MtkPmicBrokerBeginGaugeRead].Generation,
        LastResponse[MtkPmicBrokerBeginGaugeRead].Version,LastResponse[MtkPmicBrokerBeginGaugeRead].Operation,
        LastResponse[MtkPmicBrokerBeginGaugeRead].State,(unsigned long long)LastResponse[MtkPmicBrokerBeginGaugeRead].Generation,
        LastResponse[MtkPmicBrokerBeginGaugeRead].Address,LastResponse[MtkPmicBrokerBeginGaugeRead].Value);
    return Result==MaliOk;
}
static int GaugeWrite(void *Context,uint16_t Address,uint16_t Value) {
    MALI_RESULT Result=MtkSpmPmicPrmGaugeWrite16(*(uint64_t *)Context,Address,Value);
    if(Result!=MaliOk)TEST_TRACE("GaugeWrite addr=%04x value=%04x result=%u lease=%llu state=%u op=%u final=%u\n",
        Address,Value,(unsigned)Result,(unsigned long long)*(uint64_t *)Context,Core.State,
        Core.Operation,Core.FinalResult);
    return Result==MaliOk;
}
static void GaugeCurrentSnapshot(void) {
    MTK_GAUGE_CORE Gauge={0};
    MTK_GAUGE_IO Io={0};
    uint64_t Lease=0;
    uint16_t Raw=0xA55AU;
    Reset();
    PmicRegisters[0x0D0AU/2U]=0U;
    PmicRegisters[0x0D8AU/2U]=0x3456U;
    Io.Context=&Lease;
    Io.Acquire=GaugeAcquire;
    Io.Release=GaugeRelease;
    Io.Read16=GaugeRead;
    Io.Write16=GaugeWrite;
    MTK_GAUGE_RESULT GaugeStatus=MtkGaugeReadCurrent(&Gauge,&Io,&Raw);
    if(GaugeStatus!=MtkGaugeOk)
        TEST_TRACE("GaugeStatus=%u raw=%04x owned=%u quarantine=%u lease=%llu ctrl=%04x writes=%u\n",
            (unsigned)GaugeStatus,Raw,Gauge.Owned,Gauge.Quarantined,
            (unsigned long long)Lease,PmicRegisters[0x0D0AU/2U],WriteCommandCount);
    CHECK(GaugeStatus==MtkGaugeOk);
    CHECK(Raw==0x3456U && !Gauge.Owned && !Gauge.Quarantined && !Lease);
    CHECK(!Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core));
    CHECK(PmicRegisters[0x0D0AU/2U]==0U && WriteCommandCount==3U);
}

static void BatteryCurrentPrmApi(void) {
    uint16_t Raw=0xA55AU;
    Reset();OtherOwned=1;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliBusy && Raw==0xA55AU &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          PmicBatteryGaugeCore.Owned==0);
    OtherOwned=0;PmicRegisters[0x0D0AU/2U]=0U;PmicRegisters[0x0D8AU/2U]=0x4567U;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliOk && Raw==0x4567U &&
          PmicRegisters[0x0D0AU/2U]==0U && WriteCommandCount==3U &&
          !PmicBatteryCurrentContext.LeaseToken && PmicBatteryGaugeCore.Owned==0 &&
          !PmicBatteryGaugeCore.Quarantined && !Core.GaugeLeaseToken &&
          !MtkPmicBrokerBlocksUfs(&Core));
    Reset();PmicRegisters[0x0D0AU/2U]=1U;Raw=0xA55AU;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliBusy && Raw==0xA55AU &&
          PmicRegisters[0x0D0AU/2U]==1U && WriteCommandCount==0U &&
          !PmicBatteryCurrentContext.LeaseToken && PmicBatteryGaugeCore.Owned==0 &&
          !PmicBatteryGaugeCore.Quarantined && !Core.GaugeLeaseToken);
    /* An unexecuted FG read may be busy even with a lease. Successful
       unlatch and lease release must not rewrite that as a hard fault. */
    Reset();BusyGaugeReadAddress=0x0D0AU;Raw=0xA55AU;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliBusy && Raw==0xA55AU &&
          !PmicBatteryCurrentContext.LeaseToken && !Core.GaugeLeaseToken &&
          !PmicBatteryGaugeCore.Owned && !PmicBatteryGaugeCore.Quarantined &&
          WriteCommandCount==0);
    Reset();BusyGaugeReadAddress=0x0D8AU;Raw=0xA55AU;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliBusy && Raw==0xA55AU &&
          !PmicBatteryCurrentContext.LeaseToken && !Core.GaugeLeaseToken &&
          !PmicBatteryGaugeCore.Owned && !PmicBatteryGaugeCore.Quarantined &&
          PmicRegisters[0x0D0AU/2U]==0U && WriteCommandCount==3);
    BusyGaugeReadAddress=0;PmicRegisters[0x0D8AU/2U]=0x4567U;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliOk && Raw==0x4567U);
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(NULL)==MaliInvalid);
    Reset();CurrentIrql=DISPATCH_LEVEL;Raw=0xA55AU;ULONG Gets=GetCalls;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliInvalid &&
          Raw==0xA55AU && GetCalls==Gets);
}

static int32_t ExpectedStockCurrent(uint16_t Raw) {
    int64_t Value=(int64_t)(Raw<0x8000U?Raw:(Raw^0xffffU))*381470/100000;
    Value=Value*100/50;
    if(Raw>=0x8000U)Value=-Value;
    Value=Value*1010/1000;
    return (int32_t)Value;
}
static void BatteryCurrentStockUnitsApi(void) {
    int32_t Stock=0x12345678;
    Reset();OtherOwned=1;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentStockUnits(&Stock)==MaliBusy &&
          Stock==0x12345678 && !Core.GaugeLeaseToken);
    OtherOwned=0;PmicRegisters[0x0D0AU/2U]=0U;PmicRegisters[0x0D8AU/2U]=0x4567U;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentStockUnits(&Stock)==MaliOk &&
          Stock==ExpectedStockCurrent(0x4567U) && Stock>0);
    CHECK(PmicRegisters[0x0D0AU/2U]==0U && WriteCommandCount==3U &&
          !PmicBatteryCurrentContext.LeaseToken && PmicBatteryGaugeCore.Owned==0 &&
          !PmicBatteryGaugeCore.Quarantined && !Core.GaugeLeaseToken &&
          !MtkPmicBrokerBlocksUfs(&Core));
    Reset();PmicRegisters[0x0D0AU/2U]=0U;PmicRegisters[0x0D8AU/2U]=0xC123U;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentStockUnits(&Stock)==MaliOk &&
          Stock==ExpectedStockCurrent(0xC123U) && Stock<0);
    Reset();PmicRegisters[0x0D0AU/2U]=1U;Stock=0x12345678;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentStockUnits(&Stock)==MaliBusy &&
          Stock==0x12345678 && WriteCommandCount==0U &&
          !PmicBatteryCurrentContext.LeaseToken && !PmicBatteryGaugeCore.Owned);
    CHECK(MtkSpmPmicPrmReadBatteryCurrentStockUnits(NULL)==MaliInvalid);
    Reset();CurrentIrql=DISPATCH_LEVEL;Stock=0x12345678;ULONG Gets=GetCalls;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentStockUnits(&Stock)==MaliInvalid &&
          Stock==0x12345678 && GetCalls==Gets);
}

/* The stock limits are times, 32 ms for a conversion and 30 ms for a fuse
   word (mt635x-auxadc.c:36, mt635x-efuse.c:71): what ends inside them counts,
   and so does what is there at the one look taken after them. */
static void SlowConversions(void) {
    uint16_t Sample=0,Raw=0,Trim[6]={0};
    for(ULONG Late=0;Late<2;Late++) {
        const ULONGLONG Takes=Late?200000U:319000U,Delay=Late?320000U:0U;
        Reset();AccdetRaw=0x0400U;AdcTakes=Takes;LookDelay=Delay;
        CHECK(MtkSpmPmicPrmReadAccdetMv(&Sample)==MaliOk && Sample==450U && !Core.GaugeLeaseToken);
        Reset();AdcTakes=Takes;LookDelay=Delay;
        CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample)==MaliOk && Sample==0x1234U);
        Reset();AdcTakes=Takes;LookDelay=Delay;
        CHECK(MtkSpmPmicPrmReadThermalSite(2,&Raw,NULL)==MaliOk && Raw==0x602U && !Core.GaugeLeaseToken);
    }
    Reset();AccdetRaw=0x0400U;
    ULONG Before = Stalls;
    CHECK(MtkSpmPmicPrmReadAccdetMv(&Sample)==MaliOk && Sample==450U && !Core.GaugeLeaseToken);
    CHECK(Stalls>=Before+2 && !Delays && Time100ns>=800U && Time100ns<10000U);
    Reset();AdcTakes=500000U;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcTemperature,&Sample)==MaliTimeout &&
          Delays>0 && LastDelay==-10000 && !Core.GaugeLeaseToken);
    Reset();OtpTakes=299000U;
    CHECK(MtkSpmPmicPrmReadThermalSite(1,&Raw,Trim)==MaliOk && Raw==0x601U && Trim[5]==0x4aU &&
          !Core.GaugeLeaseToken);
}

static void ThermalSiteTransaction(void) {
    uint16_t Raw=0,Trim[6]={0};
    Reset();
    CHECK(MtkSpmPmicPrmReadThermalSite(4,&Raw,Trim)==MaliInvalid &&
          MtkSpmPmicPrmReadThermalSite(1,NULL,Trim)==MaliInvalid && !InvokeCalls);
    for(ULONG Site=0;Site<4;Site++) {
        Reset();
        PmicRegisters[0x012aU/2U]=0x14U;
        PmicRegisters[0x010cU/2U]=0xb0U;
        CHECK(MtkSpmPmicPrmReadThermalSite(Site,&Raw,Trim)==MaliOk);
        CHECK(Raw==(Site?0x600U+Site:0x9CDU) && LastAdcRequest==(Site?0x80U<<Site:16U));
        CHECK(OtpRowCount==6 && OtpTriggerCount==6 && !Core.GaugeLeaseToken);
        for(ULONG I=0;I<6;I++)CHECK(Trim[I]==0x40U+2*I && Trim[I]==OtpRows[I]);
        CHECK(!PmicRegisters[PMIC_OTP_READ_ENABLE/2U] && PmicRegisters[0x012aU/2U]==0x14U &&
              PmicRegisters[0x010cU/2U]==0xb0U);
        CHECK(MtkSpmPmicPrmReadThermalSite(Site,&Raw,NULL)==MaliOk && OtpRowCount==6);
    }
    Reset();Raw=0xaaaaU;Trim[0]=0x5555U;AdcAutoReady=0;
    CHECK(MtkSpmPmicPrmReadThermalSite(2,&Raw,Trim)==MaliTimeout && !Core.GaugeLeaseToken &&
          Raw==0xaaaaU && Trim[0]==0x5555U);
    Reset();OtpStuckBusy=1U;
    CHECK(MtkSpmPmicPrmReadThermalSite(3,&Raw,Trim)==MaliTimeout && !Core.GaugeLeaseToken &&
          !AdcRequestWrites && Raw==0xaaaaU && Trim[0]==0x5555U);
    /* A write that landed but reported an I/O error: its fault is closed,
       the restore verifies, the lease is returned and the next call runs. */
    Reset();FailWriteCommandAddress=PMIC_OTP_READ_ENABLE;FailWriteCommandValue=0U;
    CHECK(MtkSpmPmicPrmReadThermalSite(1,&Raw,Trim)==MaliFault && !Core.GaugeLeaseToken &&
          !AdcRequestWrites && !PmicBatteryTrimRestoreFault && !PmicBatteryRetainedLease &&
          !PmicRegisters[PMIC_OTP_READ_ENABLE/2U] && Raw==0xaaaaU && Trim[0]==0x5555U);
    CHECK(MtkSpmPmicPrmReadThermalSite(1,&Raw,Trim)==MaliOk && Raw==0x601U && Trim[0]==0x40U);
}

static void BatteryVoltageTransaction(void) {
    MTK_GAUGE_VOLTAGE_TRIM ExpectedTrim={0};
    uint16_t Voltage=0xA55AU,Expected=0;
    Reset();
    PmicRegisters[PMIC_AUXADC_DIE_TEMP_TRIM/2U]=0x0104U;
    PmicRegisters[PMIC_AUXADC_TEMP_REF_TRIM/2U]=0x0640U;
    PmicRegisters[PMIC_AUXADC_TEMP_SLOPE_TRIM/2U]=0x0002U;
    PmicRegisters[0x012aU/2U]=0x0014U;
    PmicRegisters[0x010cU/2U]=0x00b0U;
    PmicRegisters[PMIC_OTP_READ_TRIGGER/2U]=1U;
    ExpectedTrim.DieTemperature=0x0104U;
    ExpectedTrim.TemperatureReference=0x0640U;
    ExpectedTrim.TemperatureSlope=0x0002U;
    for(ULONG Index=0;Index<RTL_NUMBER_OF(ExpectedTrim.Fuse);Index++)
        ExpectedTrim.Fuse[Index]=OtpFuseWords[Index];
    CHECK(MtkGaugeCalibrateVoltage(0x1234U,0x09CDU,&ExpectedTrim,&Expected)==MtkGaugeOk);
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Voltage)==MaliOk && Voltage==Expected);
    CHECK(ReadAddressCount>=3U &&
          ReadAddresses[0]==PMIC_AUXADC_DIE_TEMP_TRIM &&
          ReadAddresses[1]==PMIC_AUXADC_TEMP_REF_TRIM &&
          ReadAddresses[2]==PMIC_AUXADC_TEMP_SLOPE_TRIM);
    CHECK(OtpTriggerCount==4U && OtpRowCount==4U &&
          OtpRows[0]==0x50U && OtpRows[1]==0x52U &&
          OtpRows[2]==0x54U && OtpRows[3]==0x56U);
    CHECK(PmicRegisters[PMIC_OTP_READ_ENABLE/2U]==0U &&
          PmicRegisters[0x012aU/2U]==0x0014U && PmicRegisters[0x010cU/2U]==0x00b0U &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          OperationCalls[MtkPmicBrokerAcquireGaugeLease]==1U &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U &&
          PmicBatteryVoltageTrimValid && !PmicBatteryTrimRestoreFault);
    OtpStuckBusy=1U;
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Voltage)==MaliOk && Voltage==Expected &&
          OtpTriggerCount==4U && OtpRowCount==4U);
    Reset();Voltage=0xA55AU;OtpStuckBusy=1U;
    PmicRegisters[0x012aU/2U]=0x0014U;PmicRegisters[0x010cU/2U]=0x00b0U;
    PmicRegisters[PMIC_OTP_READ_TRIGGER/2U]=0U;
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Voltage)==MaliTimeout && Voltage==0xA55AU &&
          PmicRegisters[PMIC_OTP_READ_ENABLE/2U]==0U &&
          PmicRegisters[0x012aU/2U]==0x0014U && PmicRegisters[0x010cU/2U]==0x00b0U &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U &&
          !PmicBatteryTrimRestoreFault && !PmicBatteryVoltageTrimValid);
    Reset();Voltage=0xA55AU;OtpStuckBusy=1U;
    PmicRegisters[0x012aU/2U]=0x0004U;
    FailWriteCommandAddress=PMIC_OTP_READ_ENABLE;FailWriteCommandValue=0U;
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Voltage)==MaliFault && Voltage==0xA55AU &&
          !PmicBatteryTrimRestoreFault && !PmicBatteryRetainedLease &&
          !PmicBatteryGaugeCore.Quarantined && !Core.GaugeLeaseToken &&
          !MtkPmicBrokerBlocksUfs(&Core) && PmicRegisters[0x012aU/2U]==0x0004U &&
          !PmicRegisters[PMIC_OTP_READ_ENABLE/2U] &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U);
    ULONG Invokes=InvokeCalls;
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Voltage)==MaliTimeout &&
          InvokeCalls>Invokes && Voltage==0xA55AU && !Core.GaugeLeaseToken);
    Reset();CurrentIrql=DISPATCH_LEVEL;Voltage=0xA55AU;ULONG Gets=GetCalls;
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Voltage)==MaliInvalid &&
          Voltage==0xA55AU && GetCalls==Gets);
}

static void BatterySnapshotTransaction(void) {
    MTK_PMIC_BATTERY_SNAPSHOT Snapshot,Expected={0};
    MTK_GAUGE_VOLTAGE_TRIM Trim={0};
    Reset();RtlZeroMemory(&Snapshot,sizeof(Snapshot));
    Snapshot.BatteryVoltageMv=0xA55AU;Snapshot.BatteryCurrentStockUnits=0x12345678;
    PmicRegisters[0x0D0AU/2U]=0U;PmicRegisters[0x0D8AU/2U]=0x3456U;
    PmicRegisters[0x0FA8U/2U]=0x0002U;
    PmicRegisters[PMIC_AUXADC_DIE_TEMP_TRIM/2U]=0x0104U;
    PmicRegisters[PMIC_AUXADC_TEMP_REF_TRIM/2U]=0x0640U;
    PmicRegisters[PMIC_AUXADC_TEMP_SLOPE_TRIM/2U]=0x0002U;
    PmicRegisters[0x012aU/2U]=0x0014U;PmicRegisters[0x010cU/2U]=0x00b0U;
    PmicRegisters[PMIC_OTP_READ_TRIGGER/2U]=1U;
    Trim.DieTemperature=0x0104U;Trim.TemperatureReference=0x0640U;
    Trim.TemperatureSlope=0x0002U;
    for(ULONG Index=0;Index<RTL_NUMBER_OF(Trim.Fuse);Index++)Trim.Fuse[Index]=OtpFuseWords[Index];
    CHECK(MtkGaugeCalibrateVoltage(0x1234U,0x09CDU,&Trim,&Expected.BatteryVoltageMv)==MtkGaugeOk);
    CHECK(MtkGaugeBatteryTemperature(0x05ABU,0x0B00U,0x3456U,
          &Expected.BatteryTemperatureDeciC)==MtkGaugeOk);
    CHECK(MtkGaugeConvertCurrent(0x3456U,MTK_GAUGE_CURRENT_SENSE_INTERNAL,
          MTK_GAUGE_CURRENT_TUNE_INTERNAL,&Expected.BatteryCurrentStockUnits)==MtkGaugeOk);
    uint8_t StoredSoc=UINT8_MAX;
    PmicRegisters[PMIC_FG_AL_SOC_ADDRESS/2U]=(63U<<9)|1U;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,&StoredSoc)==MaliOk &&
          StoredSoc==63U &&
          Snapshot.BatteryVoltageMv==Expected.BatteryVoltageMv &&
          Snapshot.BatteryTemperatureDeciC==Expected.BatteryTemperatureDeciC &&
          Snapshot.BatteryCurrentStockUnits==Expected.BatteryCurrentStockUnits &&
          Snapshot.BatteryAdcRaw==0x1234U && Snapshot.ChipTemperatureAdcRaw==0x09CDU &&
          Snapshot.ThermistorAdcRaw==0x05ABU && Snapshot.BifAdcRaw==0x0B00U &&
          Snapshot.CurrentRaw==0x3456U);
    CHECK(OperationCalls[MtkPmicBrokerAcquireGaugeLease]==1U &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U &&
          AdcRequestWrites==4U && OtpTriggerCount==4U &&
          PmicRegisters[0x0FA8U/2U]==0x0002U &&
          PmicRegisters[0x012aU/2U]==0x0014U && PmicRegisters[0x010cU/2U]==0x00b0U &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          !PmicBatteryCurrentContext.LeaseToken && !PmicBatteryGaugeCore.Owned);
    OtpStuckBusy=1U;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL)==MaliOk &&
          OtpTriggerCount==4U && OtpRowCount==4U &&
          OperationCalls[MtkPmicBrokerAcquireGaugeLease]==2U &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==2U);

    /* Only an observed foreign FG latch permits same-lease voltage. */
    uint8_t Partial = 0;
    ULONG AdcBeforePartial = AdcRequestWrites;
    MTK_PMIC_BATTERY_SNAPSHOT VoltageSnapshot={0};
    PmicRegisters[0x0D0AU/2U]=0x0010U;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&VoltageSnapshot,NULL,&Partial,NULL)==MaliOk &&
          Partial==1 && VoltageSnapshot.BatteryVoltageMv==Expected.BatteryVoltageMv &&
          !VoltageSnapshot.CurrentRaw && !VoltageSnapshot.BifAdcRaw &&
          !VoltageSnapshot.BatteryCurrentStockUnits && !VoltageSnapshot.BatteryTemperatureDeciC &&
          !Core.GaugeLeaseToken && !PmicBatteryGaugeCore.Owned &&
          PmicRegisters[0x0D0AU/2U]==0x0010U && AdcRequestWrites==AdcBeforePartial+3U);
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&VoltageSnapshot,NULL,NULL,NULL)==MaliBusy &&
          PmicRegisters[0x0D0AU/2U]==0x0010U);
    ULONG PriorReleases=OperationCalls[MtkPmicBrokerReleaseGaugeLease];
    PmicRegisters[0x0D0AU/2U]=0;
    /* Only temperature conversion fails. The lease is returned and a fresh
       independent voltage read still works. */
    ThermistorAdcRaw=0;
    uint8_t TemperatureInvalid=0;
    MTK_PMIC_BATTERY_SNAPSHOT BeforeTemperatureFailure=Snapshot;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,&TemperatureInvalid,NULL,NULL)==MaliInvalid &&
          TemperatureInvalid==1 && memcmp(&Snapshot,&BeforeTemperatureFailure,sizeof(Snapshot))==0 &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==PriorReleases+1U);
    uint16_t FallbackVoltage=0;
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&FallbackVoltage)==MaliOk &&
          FallbackVoltage==Expected.BatteryVoltageMv &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==PriorReleases+2U);

    /* Failed release cannot authorize the voltage-only fallback. */
    InvokeStatusOperation=MtkPmicBrokerReleaseGaugeLease;InvokeStatusOnce=1;InvokeStatus=STATUS_TIMEOUT;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,&TemperatureInvalid,NULL,NULL)==MaliFault &&
          TemperatureInvalid==0 && memcmp(&Snapshot,&BeforeTemperatureFailure,sizeof(Snapshot))==0 &&
          PmicBatteryRetainedLease && !PmicBatteryGaugeCore.Quarantined &&
          !PmicBatteryCurrentContext.LeaseToken);
    /* The next call gives the lease back first (the firmware confirms the
       release it already did), then samples. */
    ThermistorAdcRaw=0x05ABU;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,&TemperatureInvalid,NULL,NULL)==MaliOk &&
          !PmicBatteryRetainedLease && !Core.GaugeLeaseToken &&
          Snapshot.BatteryVoltageMv==Expected.BatteryVoltageMv);
    Reset();
    PmicRegisters[0x0D0AU/2U]=0x0010U;
    InvokeStatusOperation=MtkPmicBrokerReleaseGaugeLease;InvokeStatusOnce=1;InvokeStatus=STATUS_TIMEOUT;
    Partial=1;
    BeforeTemperatureFailure=Snapshot;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,&Partial,NULL)==MaliFault &&
          !Partial && memcmp(&Snapshot,&BeforeTemperatureFailure,sizeof(Snapshot))==0 &&
          PmicBatteryRetainedLease && PmicRegisters[0x0D0AU/2U]==0x0010U);
    Reset();AdcAutoReady=0;Snapshot.BatteryVoltageMv=0xA55AU;
    Snapshot.BatteryCurrentStockUnits=0x12345678;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL)==MaliTimeout &&
          Snapshot.BatteryVoltageMv==0xA55AU &&
          Snapshot.BatteryCurrentStockUnits==0x12345678 &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U);
    Reset();
    memset(&Snapshot,0xA5,sizeof(Snapshot));
    MTK_PMIC_BATTERY_SNAPSHOT BeforeFailure=Snapshot;
    PmicRegisters[0x0D0AU/2U]=0U;PmicRegisters[0x0D8AU/2U]=0x3456U;
    PmicRegisters[0x0FA8U/2U]=0x0002U;
    FailWriteCommandAddress=PMIC_AUXADC_BIF_CONTROL_ADDRESS;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL)==MaliFault &&
          memcmp(&Snapshot,&BeforeFailure,sizeof(Snapshot))==0 &&
          !PmicBatteryBifRestoreFault && PmicRegisters[0x0FA8U/2U]==0x0002U &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U);
    Reset();CurrentIrql=DISPATCH_LEVEL;Snapshot.BatteryVoltageMv=0xA55AU;
    ULONG Gets=GetCalls;
    TemperatureInvalid=1;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,&TemperatureInvalid,NULL,NULL)==MaliInvalid &&
          TemperatureInvalid==0 && Snapshot.BatteryVoltageMv==0xA55AU && GetCalls==Gets);
    TemperatureInvalid=1;
    CHECK(MtkSpmPmicPrmReadBatterySnapshotSeed(NULL,&TemperatureInvalid,NULL,NULL)==MaliInvalid && TemperatureInvalid==0);
}

static void BatteryTemperatureTransaction(void) {
    int32_t Temperature=0x12345678,Expected=0;
    Reset();PmicRegisters[0x0D8AU/2U]=0x3456U;PmicRegisters[0x0FA8U/2U]=2U;
    CHECK(MtkGaugeBatteryTemperature(0x05ABU,0x0B00U,0x3456U,&Expected)==MtkGaugeOk);
    CHECK(MtkSpmPmicPrmReadBatteryTemperatureDeciC(&Temperature)==MaliOk &&
          Temperature==Expected);
    CHECK(PmicRegisters[0x0FA8U/2U]==2U && !Core.GaugeLeaseToken &&
          !MtkPmicBrokerBlocksUfs(&Core) && !PmicBatteryCurrentContext.LeaseToken &&
          PmicBatteryGaugeCore.Owned==0 && !PmicBatteryGaugeCore.Quarantined &&
          OperationCalls[MtkPmicBrokerAcquireGaugeLease]==1U &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U);
    Reset();AdcAutoReady=0;PmicRegisters[0x0D8AU/2U]=0x3456U;Temperature=0x12345678;
    CHECK(MtkSpmPmicPrmReadBatteryTemperatureDeciC(&Temperature)==MaliTimeout &&
          Temperature==0x12345678 && !Core.GaugeLeaseToken &&
          !MtkPmicBrokerBlocksUfs(&Core) && !PmicBatteryCurrentContext.LeaseToken);
}

static void AccdetConfig(void) {
    uint8_t Restore=0;
    const MTK_PMIC_ACCDET_REGISTER *Profile=MtkPmicAccdetProfile();
    Reset();RejectAccdetConfig=1;
    CHECK(MtkSpmPmicPrmConfigureAccdet(1,&Restore)==MaliUnsupported && !Restore &&
          !WriteCommandCount && !Core.AccdetCaptured && !Core.GaugeLeaseToken);
    Reset();PmicRegisters[0x250a/2]=1;
    CHECK(MtkSpmPmicPrmConfigureAccdet(1,&Restore)==MaliInvalid && !Restore &&
          !WriteCommandCount && !Core.AccdetCaptured && !Core.GaugeLeaseToken);
    for(unsigned Fault=0;Fault<2;++Fault) {
        Reset();
        uint16_t Original[MtkAccdetRegisterCount];
        for(unsigned I=0;I<MtkAccdetRegisterCount;++I)
            Original[I]=PmicRegisters[Profile[I].Address/2]=(uint16_t)(I?0xaa5aU:0x0084U);
        if(Fault)DropAccdetWrite=0x2514;
        CHECK(MtkSpmPmicPrmConfigureAccdet(1,&Restore)==(Fault?MaliFault:MaliOk));
        if(!Fault) {
            uint8_t Ab=0;
            CHECK(Restore && Core.AccdetCaptured && !Core.GaugeLeaseToken && Delays==2 && LastDelay==-10000);
            CHECK(PmicRegisters[0x250a/2]==0x81 && PmicRegisters[0x2228/2]==(0xaa5a&~0xe0));
            PmicRegisters[0x2524/2]=0x40;
            CHECK(MtkSpmPmicPrmReadAccdetState(&Ab)==MaliOk && Ab==1);
            CHECK(MtkSpmPmicPrmConfigureAccdet(1,&Restore)==MaliBusy && Restore);
            PmicRegisters[0x220c/2]^=6;
            Original[2]^=6;
            CHECK(MtkSpmPmicPrmConfigureAccdet(0,&Restore)==MaliOk);
        }
        CHECK(!Restore && !Core.AccdetCaptured && !Core.GaugeLeaseToken);
        for(unsigned I=0;I<MtkAccdetRegisterCount;++I)
            CHECK(PmicRegisters[Profile[I].Address/2]==Original[I]);
    }
    /* A configuration write that faulted is closed at once; the inherited
       profile is restored in the same call and the lease returned. */
    Reset();
    for(unsigned I=0;I<MtkAccdetRegisterCount;++I)
        PmicRegisters[Profile[I].Address/2]=(uint16_t)(I?0xaa5aU:0x0084U);
    FailWriteCommandAddress=0x2514;
    CHECK(MtkSpmPmicPrmConfigureAccdet(1,&Restore)==MaliFault && !Restore &&
          !Core.AccdetCaptured && !Core.GaugeLeaseToken &&
          !PmicOutstanding.Generation && !PmicBatteryRetainedLease);
    Reset();
}

static void AccdetStateSnapshots(void) {
    uint8_t Ab=99;
    Reset();
    CHECK(MtkSpmPmicPrmReadAccdetState(NULL)==MaliInvalid);
    for(unsigned I=2;I<8;++I) {
        Reset();PmicRegisters[0x250a/2]=I;
        CHECK(MtkSpmPmicPrmReadAccdetState(&Ab)==MaliOffline && Ab==99 && !WriteCommandCount);
    }
    Reset();
    CHECK(MtkSpmPmicPrmReadAccdetState(&Ab)==MaliOffline && Ab==99 && !Core.GaugeLeaseToken);
    for(unsigned I=0;I<4;++I) {
        Reset();PmicRegisters[0x250a/2]=1;PmicRegisters[0x2524/2]=0x813fU|(I<<6);
        CHECK(MtkSpmPmicPrmReadAccdetState(&Ab)==MaliOk && Ab==I &&
              !WriteCommandCount && !Core.GaugeLeaseToken);
    }
    for(unsigned I=0;I<4;++I) {
        Reset();PmicRegisters[0x250a/2]=1;Ab=99;
        if(I<2)PmicRegisters[0x2520/2]=4U<<I;
        if(I==2)DetachDuringAb=1;
        if(I==3)PmicRegisters[0x2524/2]=0xffff;
        CHECK(MtkSpmPmicPrmReadAccdetState(&Ab)==MaliOffline && Ab==99 &&
              !WriteCommandCount && !Core.GaugeLeaseToken);
    }
    Reset();PmicRegisters[0x250a/2]=1;
    InvokeStatusOperation=MtkPmicBrokerReleaseGaugeLease;InvokeStatusOnce=1;InvokeStatus=STATUS_TIMEOUT;
    CHECK(MtkSpmPmicPrmReadAccdetState(&Ab)==MaliFault && Ab==99 &&
          PmicBatteryRetainedLease);
    CHECK(MtkSpmPmicPrmReadAccdetState(&Ab)==MaliOk && Ab==0 && !PmicBatteryRetainedLease &&
          !Core.GaugeLeaseToken);
}

static void AccdetTrimSnapshots(void) {
    uint8_t Trim=0x5a;
    Reset();RejectAccdetTrim=1;
    CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliUnsupported && Trim==0x5a &&
          !Core.GaugeLeaseToken && !WriteCommandCount && !ReadAddressCount);
    /* The boot chain hands RG_OTP_RD_SW over as 1: read, then leave 0 like the stock driver. */
    Reset();PmicRegisters[PMIC_OTP_READ_ENABLE/2]=1;AccdetWord=0xa53cU;
    CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliOk && Trim==0x3c && OtpTriggerCount==1 &&
          !Core.GaugeLeaseToken && !PmicRegisters[PMIC_OTP_READ_ENABLE/2]);
    /* Bits outside RD_SW are unexplained: no OTP access, register untouched. */
    Trim=0x5a;
    Reset();PmicRegisters[PMIC_OTP_READ_ENABLE/2]=3;
    CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliBusy && Trim==0x5a &&
          !OtpTriggerCount && !Core.GaugeLeaseToken && PmicRegisters[PMIC_OTP_READ_ENABLE/2]==3);
    Reset();OtpStuckBusy=1;
    CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliTimeout && Trim==0x5a &&
          !Core.GaugeLeaseToken && !PmicRegisters[PMIC_OTP_READ_ENABLE/2]);
    Reset();FailWriteCommandAddress=PMIC_OTP_READ_ENABLE;FailWriteCommandValue=0;
    CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliFault && Trim==0x5a &&
          !Core.GaugeLeaseToken && !PmicBatteryTrimRestoreFault &&
          !PmicRegisters[PMIC_OTP_READ_ENABLE/2]);
    Reset();InvokeStatusOperation=MtkPmicBrokerReleaseGaugeLease;InvokeStatusOnce=1;InvokeStatus=STATUS_TIMEOUT;
    CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliFault && Trim==0x5a &&
          PmicBatteryRetainedLease);
    CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliOk && Trim==0 && !PmicBatteryRetainedLease);
    for(unsigned I=0;I<256;++I) {
        Reset();
        PmicRegisters[0x012aU/2]=0x124U;
        PmicRegisters[0x010cU/2]=0x411U;
        AccdetWord=(uint16_t)(I|0xa500U);
        CHECK(MtkSpmPmicPrmReadAccdetTrim(&Trim)==MaliOk && Trim==I);
        CHECK(OtpRowCount==1 && OtpRows[0]==230 && OtpTriggerCount==1);
        CHECK(!Core.GaugeLeaseToken &&
              !PmicRegisters[PMIC_OTP_READ_ENABLE/2] &&
              PmicRegisters[0x012aU/2]==0x124U && PmicRegisters[0x010cU/2]==0x411U);
    }
}

static void AccdetAdcSnapshots(void) {
    uint16_t Mv=0xA55A;
    uint64_t Lease=0;
    Reset();
    CHECK(MtkSpmPmicPrmReadAccdetMv(NULL)==MaliInvalid && !AdcRequestWrites);
    CurrentIrql=DISPATCH_LEVEL;
    CHECK(MtkSpmPmicPrmReadAccdetMv(&Mv)==MaliInvalid && Mv==0xA55A && !AdcRequestWrites);
    Reset();RejectAccdet=1;
    CHECK(MtkSpmPmicPrmReadAccdetMv(&Mv)==MaliUnsupported && Mv==0xA55A &&
          !Core.GaugeLeaseToken && !AdcRequestWrites);
    Reset();
    CHECK(MtkSpmPmicPrmAcquireGaugeLease(&Lease)==MaliOk);
    CHECK(MtkSpmPmicPrmReadAccdetMv(&Mv)==MaliBusy && !AdcRequestWrites &&
          Core.GaugeLeaseToken==Lease);
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Lease)==MaliOk);
    Reset();AdcAutoReady=0;
    CHECK(MtkSpmPmicPrmReadAccdetMv(&Mv)==MaliTimeout && Mv==0xA55A &&
          !Core.GaugeLeaseToken && AdcRequestWrites==1);
    Reset();InvokeStatusOperation=MtkPmicBrokerReleaseGaugeLease;InvokeStatusOnce=1;InvokeStatus=STATUS_TIMEOUT;
    CHECK(MtkSpmPmicPrmReadAccdetMv(&Mv)==MaliFault && Mv==0xA55A &&
          PmicBatteryRetainedLease);
    CHECK(MtkSpmPmicPrmReadAccdetMv(&Mv)==MaliOk && !PmicBatteryRetainedLease &&
          !Core.GaugeLeaseToken);
    for(unsigned I=0;I<4096;++I) {
        Reset();AccdetRaw=(uint16_t)I;
        CHECK(MtkSpmPmicPrmReadAccdetMv(&Mv)==MaliOk && Mv==(I*1800U>>12));
        CHECK(AdcRequestWrites==1 && LastAdcRequest==32 && WriteCommandCount==1 &&
              WriteCommandAddresses[0]==0x1108U && ReadAddresses[ReadAddressCount-1]==0x1092U);
        CHECK(!Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core));
    }
    CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Mv)==MaliOk &&
          LastAdcRequest==1U && Mv==0x1234U);
}

static void BatteryAdcSnapshots(void) {
    static const struct {MTK_PMIC_BATTERY_ADC_CHANNEL Channel;uint16_t Request,Expected;} Cases[]={
        {MtkPmicBatteryAdcVoltage,1U,0x1234U},
        {MtkPmicBatteryAdcTemperature,8U,0x05ABU},
        {MtkPmicBatteryAdcChipTemperature,16U,0x09CDU},
        {MtkPmicBatteryAdcBifVoltage,0x0800U,0x0B00U}
    };
    for(ULONG Index=0;Index<RTL_NUMBER_OF(Cases);++Index) {
        Reset();uint16_t Sample=0xA55AU;
        if(Cases[Index].Channel==MtkPmicBatteryAdcBifVoltage)
            PmicRegisters[0x0FA8U/2U]=0x0002U;
        CHECK(TestAdcRaw(Cases[Index].Channel,&Sample)==MaliOk &&
              Sample==Cases[Index].Expected);
        CHECK(AdcRequestWrites==1U && LastAdcRequest==Cases[Index].Request &&
              !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
              Core.State==MtkPmicBrokerStateIdle);
        if(Cases[Index].Channel==MtkPmicBatteryAdcBifVoltage) {
            CHECK(WriteCommandCount==3U && WriteCommandAddresses[0]==0x0FA8U &&
                  WriteCommandValues[0]==0U && WriteCommandAddresses[1]==0x1108U &&
                  WriteCommandValues[1]==0x0800U && WriteCommandAddresses[2]==0x0FA8U &&
                  WriteCommandValues[2]==0x0002U && PmicRegisters[0x0FA8U/2U]==0x0002U);
        } else {
            CHECK(WriteCommandCount>=1U && WriteCommandAddresses[0]==0x1108U &&
                  WriteCommandValues[0]==Cases[Index].Request);
        }
    }
    uint16_t Sample=0xA55AU;
    Reset();AdcAutoReady=0;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample)==MaliTimeout &&
          Sample==0xA55AU && !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core) &&
          Core.State==MtkPmicBrokerStateIdle);
    CHECK(AdcRequestWrites==1U && LastAdcRequest==1U &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1U);
    Reset();PmicRegisters[0x0FA8U/2U]=0x0002U;AdcAutoReady=0;Sample=0xA55AU;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcBifVoltage,&Sample)==MaliTimeout &&
          Sample==0xA55AU && PmicRegisters[0x0FA8U/2U]==0x0002U &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core));
    Reset();PmicRegisters[0x0FA8U/2U]=0x0002U;Sample=0xA55AU;
    FailWriteCommandAddress=0x0FA8U;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcBifVoltage,&Sample)==MaliFault &&
          Sample==0xA55AU && !PmicBatteryBifRestoreFault && PmicRegisters[0x0FA8U/2U]==0x0002U &&
          !Core.GaugeLeaseToken && !MtkPmicBrokerBlocksUfs(&Core));
    CHECK(TestAdcRaw(MtkPmicBatteryAdcBifVoltage,&Sample)==MaliOk &&
          Sample==0x0B00U && PmicRegisters[0x0FA8U/2U]==0x0002U);
    Reset();InvokeStatusOperation=MtkPmicBrokerReleaseGaugeLease;InvokeStatusOnce=1;InvokeStatus=STATUS_TIMEOUT;Sample=0xA55AU;
    MALI_RESULT ReleaseFailure=TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample);
    CHECK(ReleaseFailure==MaliFault && Sample==0xA55AU && PmicBatteryRetainedLease &&
          !PmicBatteryGaugeCore.Quarantined && !PmicBatteryTrimRestoreFault);
    CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample)==MaliOk &&
          Sample==0x1234U && !PmicBatteryRetainedLease && !Core.GaugeLeaseToken);
}

/* STATUS_PRM_INTERFACE_INACCESSIBLE (the PRM interface closed) and
   STATUS_PRM_CONCURRENT_OPERATION (another caller inside the module past the
   wait of PrmSession.c) mean the call did not run: nothing is recorded, and a
   contended broker call is asked again within the budget of its job. */
static void PrmNotRun(void) {
    uint16_t Value;
    uint64_t Lease;

    Reset();Value=0xa55a;PrmRefuseQuery=1;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOffline && Value==0xa55a && !InvokeCalls && !Delays);
    Reset();Value=0xa55a;PrmRefuseOperation=MtkPmicBrokerBeginRead;PrmRefuseInvoke=1;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOffline && Value==0xa55a && !InvokeCalls &&
          Core.State==MtkPmicBrokerStateIdle && !PmicOutstanding.Generation);
    /* v2: the key IRQ query, and the Begin of a lease job. */
    Reset();PrmRefuseOperation=MtkPmicBrokerQuery;PrmRefuseInvoke=1;
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliOffline && !Delays && !Stalls);
    Reset();PmicRegisters[0x910/2]=0x42;Lease=0;
    PrmRefuseOperation=MtkPmicBrokerAcquireKeyLease;PrmRefuseInvoke=1;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOffline && !Lease && !PmicKeyLeaseToken);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease && PmicRegisters[0x910/2]==0x47);
    /* The interface closing inside an accepted job (PRM device removal): the
       job cannot finish, uncertain as any such job. */
    Reset();Value=0xa55a;PrmRefuseOperation=MtkPmicBrokerStep;PrmRefuseInvoke=1;
    PmicRegisters[0x1520/2]=0x31;
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOffline && Value==0xa55a &&
          PmicOutstanding.Generation==Core.Generation && Core.State==MtkPmicBrokerStatePending);
    CHECK(MtkSpmPmicPrmRead16(0x1520,&Value)==MaliOk && Value==0x31 &&
          !PmicOutstanding.Generation && Core.Generation==2);

    /* Contention at a Query, a Begin and a Step: polled, then done. */
    static const uint16_t Contended[]={MtkPmicBrokerQuery,MtkPmicBrokerAcquireKeyLease,MtkPmicBrokerStep};
    for(ULONG I=0;I<RTL_NUMBER_OF(Contended);I++) {
        Reset();Lease=0;PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
        PrmRefuseOperation=Contended[I];PrmRefuseInvoke=3;
        CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease && PrmRefusals==3 &&
              Stalls>=3 && !Delays);
    }
    /* Kept out for the whole 100 ms: MaliBusy, nothing accepted. About 1 ms
       of 10 us stalls, then 1 ms sleeps. */
    for(ULONG I=0;I<2;I++) {
        Reset();Lease=0xa55a;PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
        PrmRefuseOperation=Contended[I];PrmRefuseInvoke=0xffffffffU;
        CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliBusy && Lease==0xa55a &&
              Stalls==PMIC_PRM_SPIN_POLLS && Delays>0 && LastDelay==-PMIC_PRM_SLEEP_100NS &&
              Time100ns>=PMIC_PRM_BEGIN_LIMIT_100NS &&
              Time100ns<PMIC_PRM_BEGIN_LIMIT_100NS+2*PMIC_PRM_SLEEP_100NS &&
              Core.State==MtkPmicBrokerStateIdle && !Core.Generation && !PmicOutstanding.Generation);
    }
}

static void GaugeReleaseContention(void) {
    uint64_t Lease=0;

    Reset();
    CHECK(MtkSpmPmicPrmAcquireGaugeLease(&Lease)==MaliOk && Lease);
    PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
    PrmRefuseOperation=MtkPmicBrokerReleaseGaugeLease;
    PrmRefuseInvoke=2;
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Lease)==MaliOk && PrmRefusals==2 && !Core.GaugeLeaseToken);

    Reset();Lease=0;
    CHECK(MtkSpmPmicPrmAcquireGaugeLease(&Lease)==MaliOk && Lease);
    ForceBusy[MtkPmicBrokerReleaseGaugeLease]=100000U;Time100ns=0;
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Lease)==MaliBusy && Core.GaugeLeaseToken==Lease &&
          Time100ns>=PMIC_PRM_BEGIN_LIMIT_100NS);
    ForceBusy[MtkPmicBrokerReleaseGaugeLease]=0;
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Lease)==MaliOk && !Core.GaugeLeaseToken);
}

/* Busy boundary trace: which boundary answered Busy, and for the battery
   snapshot which one made the call Busy. */
static MTK_PMIC_BUSY_TRACE BusyT;
static void BusyReset(void) {
    Reset();RtlZeroMemory(&PmicBusyTrace,sizeof(PmicBusyTrace));
}
static void BusySnapshotSetup(void) {
    PmicRegisters[0x0D0AU/2U]=0U;PmicRegisters[0x0D8AU/2U]=0x3456U;
    PmicRegisters[0x0FA8U/2U]=0x0002U;
    PmicRegisters[PMIC_AUXADC_DIE_TEMP_TRIM/2U]=0x0104U;
    PmicRegisters[PMIC_AUXADC_TEMP_REF_TRIM/2U]=0x0640U;
    PmicRegisters[PMIC_AUXADC_TEMP_SLOPE_TRIM/2U]=0x0002U;
    PmicRegisters[0x012aU/2U]=0x0014U;PmicRegisters[0x010cU/2U]=0x00b0U;
    PmicRegisters[PMIC_OTP_READ_TRIGGER/2U]=1U;
    PmicRegisters[PMIC_FG_AL_SOC_ADDRESS/2U]=(63U<<9)|1U;
}
static void BusySeen(const char *Name,int Result) {
    (void)Name;(void)Result;
    MtkSpmPmicPrmReadBusyTrace(&BusyT);
}
static void BusyTraceBoundaries(void) {
    MTK_PMIC_BATTERY_SNAPSHOT Snapshot;
    uint16_t Value;uint64_t Lease;MALI_RESULT R;

    RtlZeroMemory(&Snapshot,sizeof(Snapshot));
    BusyReset();MtkSpmPmicPrmReadBusyTrace(NULL);BusySeen("empty",0);
    CHECK(BusyT.Magic==MTK_PMIC_BUSY_TRACE_MAGIC && BusyT.Version==MTK_PMIC_BUSY_TRACE_VERSION &&
          BusyT.Size==164U && !BusyT.Total && !BusyT.BatteryCalls);

    /* prm.sys keeps a call out: the Query, then the Begin of a job. */
    BusyReset();PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
    PrmRefuseOperation=MtkPmicBrokerQuery;PrmRefuseInvoke=0xffffffffU;
    R=MtkSpmPmicPrmQueryKeyIrq();BusySeen("invoke-query",(int)R);
    CHECK(R==MaliBusy && BusyT.Total && BusyT.BySource[MtkPmicBusySourcePrm]==BusyT.Total &&
          BusyT.ByPhase[MtkPmicBusyPhaseQuery]==BusyT.Total &&
          BusyT.Last.Operation==MtkPmicBrokerQuery &&
          BusyT.Last.Detail==(uint32_t)STATUS_PRM_CONCURRENT_OPERATION);
    BusyReset();Value=0xa55a;PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
    PrmRefuseOperation=MtkPmicBrokerBeginRead;PrmRefuseInvoke=0xffffffffU;
    R=MtkSpmPmicPrmRead16(0x1520,&Value);BusySeen("invoke-begin",(int)R);
    CHECK(R==MaliBusy && BusyT.Total && BusyT.First.Source==MtkPmicBusySourcePrm &&
          BusyT.First.Phase==MtkPmicBusyPhaseOperation && BusyT.First.Operation==MtkPmicBrokerBeginRead);

    /* The firmware broker answers Busy: at an acquire, at a Begin, at the Ack. */
    BusyReset();Lease=0;ForceBusy[MtkPmicBrokerAcquireKeyLease]=100000U;
    R=MtkSpmPmicPrmAcquireKeyIrqLease(&Lease);BusySeen("wire-acquire",(int)R);
    CHECK(R==MaliBusy && BusyT.ByPhase[MtkPmicBusyPhaseAcquire] && BusyT.BySource[MtkPmicBusySourceWire] &&
          BusyT.First.Source==MtkPmicBusySourceWire && BusyT.First.Phase==MtkPmicBusyPhaseAcquire &&
          BusyT.First.Operation==MtkPmicBrokerAcquireKeyLease && !BusyT.First.Detail);
    BusyReset();PmicRegisters[0x1520/2]=1;Value=0;ForceBusy[MtkPmicBrokerBeginRead]=1;
    R=MtkSpmPmicPrmRead16(0x1520,&Value);BusySeen("wire-begin",(int)R);
    CHECK(R==MaliOk && BusyT.Total==1U && BusyT.First.Source==MtkPmicBusySourceWire &&
          BusyT.First.Phase==MtkPmicBusyPhaseOperation && BusyT.First.Operation==MtkPmicBrokerBeginRead);
    BusyReset();PmicRegisters[0x1520/2]=1;Value=0;ForceBusy[MtkPmicBrokerAck]=1;
    R=MtkSpmPmicPrmRead16(0x1520,&Value);BusySeen("wire-ack",(int)R);
    CHECK(R==MaliOk && BusyT.Total==1U && BusyT.First.Source==MtkPmicBusySourceWire &&
          BusyT.First.Phase==MtkPmicBusyPhaseAck && BusyT.First.Operation==MtkPmicBrokerAck);

    /* Battery snapshot: a good one, a gauge lease kept out, a stuck OTP register. */
    BusyReset();BusySnapshotSetup();
    R=MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL);BusySeen("bat-ok",(int)R);
    CHECK(R==MaliOk && BusyT.BatteryCalls==1U && !BusyT.BatteryBusy && !BusyT.Total &&
          BusyT.BatteryLastResult==(uint32_t)MaliOk);
    BusyReset();BusySnapshotSetup();ForceBusy[MtkPmicBrokerAcquireGaugeLease]=100000U;
    R=MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL);BusySeen("bat-acquire",(int)R);
    CHECK(R==MaliBusy && BusyT.BatteryBusy==1U && !BusyT.BatteryBusyUnattributed &&
          BusyT.BatteryLast.Source==MtkPmicBusySourceWire && BusyT.BatteryLast.Phase==MtkPmicBusyPhaseAcquire &&
          BusyT.BatteryLast.Operation==MtkPmicBrokerAcquireGaugeLease);
    /* RD_SW handed over as 1 by the boot chain (every tablet boot so far):
       not a Busy, the snapshot reads the trims and leaves RD_SW at 0. */
    BusyReset();BusySnapshotSetup();PmicRegisters[PMIC_OTP_READ_ENABLE/2U]=1U;
    R=MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL);BusySeen("bat-otp-inherited",(int)R);
    CHECK(R==MaliOk && !BusyT.Total && BusyT.BatteryCalls==1U && !BusyT.BatteryBusy &&
          BusyT.BatteryLastResult==(uint32_t)MaliOk && OtpTriggerCount==4U &&
          !PmicRegisters[PMIC_OTP_READ_ENABLE/2U] && !Core.GaugeLeaseToken);
    /* Bits outside RD_SW, or the busy bit set, before the trim read: a Register event. */
    BusyReset();BusySnapshotSetup();PmicRegisters[PMIC_OTP_READ_ENABLE/2U]=2U;
    R=MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL);BusySeen("bat-otp-enable",(int)R);
    CHECK(R==MaliBusy && BusyT.Total==1U && BusyT.BySource[MtkPmicBusySourceRegister]==1U &&
          BusyT.BatteryBusy==1U && !BusyT.BatteryBusyUnattributed &&
          BusyT.BatteryLast.Source==MtkPmicBusySourceRegister && BusyT.BatteryLast.Phase==MtkPmicBusyPhaseNone &&
          BusyT.BatteryLast.Detail==0x10002U && PmicRegisters[PMIC_OTP_READ_ENABLE/2U]==2U);
    BusyReset();BusySnapshotSetup();PmicRegisters[PMIC_OTP_READ_BUSY/2U]=1U;
    R=MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL);BusySeen("bat-otp-busy",(int)R);
    CHECK(R==MaliBusy && BusyT.Total==1U && BusyT.BySource[MtkPmicBusySourceRegister]==1U &&
          BusyT.BatteryBusy==1U && !BusyT.BatteryBusyUnattributed &&
          BusyT.BatteryLast.Source==MtkPmicBusySourceRegister && BusyT.BatteryLast.Phase==MtkPmicBusyPhaseNone &&
          BusyT.BatteryLast.Detail==0x20001U);
    /* A busy bit that never clears after the trigger is a timeout, not a Busy answer. */
    BusyReset();BusySnapshotSetup();OtpStuckBusy=1U;
    R=MtkSpmPmicPrmReadBatterySnapshotSeed(&Snapshot,NULL,NULL,NULL);BusySeen("bat-otp-stuck",(int)R);
    CHECK(R==MaliTimeout && !BusyT.Total && BusyT.BatteryCalls==1U && !BusyT.BatteryBusy &&
          BusyT.BatteryLastResult==(uint32_t)MaliTimeout);

    Reset();
}
/* An accepted job this client cannot finish in its budget is recorded; the
   next call resolves it first as its owner and adopts what it did. */
static void OutstandingJobs(void) {
    MTK_PMIC_KEY_IRQ_SNAPSHOT Snapshot;
    uint64_t Lease=0,Gauge=0,Old=0;
    uint16_t Value=0;
    ULONG Invokes,Writes,Releases,Begins;

    /* Acknowledgement kept out: MaliTimeout, job recorded. */
    Reset();PmicRegisters[0x910/2]=0x42;Lease=0xbeef;
    ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliTimeout && Lease==0xbeef && !PmicKeyLeaseToken &&
          PmicOutstanding.Generation==Core.Generation && Core.State==MtkPmicBrokerStateDone &&
          Core.KeyLeaseToken==Core.Generation);
    /* Still the current job at the next call: acknowledged and adopted. */
    ForceBusy[MtkPmicBrokerAck]=0;Begins=OperationCalls[MtkPmicBrokerAcquireKeyLease];
    CHECK(MtkSpmPmicPrmQueryKeyIrq()==MaliOk && !PmicOutstanding.Generation &&
          Core.State==MtkPmicBrokerStateIdle && PmicKeyLeaseToken==Core.KeyLeaseToken);
    Invokes=InvokeCalls;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Core.KeyLeaseToken &&
          InvokeCalls==Invokes && OperationCalls[MtkPmicBrokerAcquireKeyLease]==Begins);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !Core.KeyLeaseToken &&
          PmicRegisters[0x910/2]==0x42);

    /* Orphaned: another path's call took the finished job over after 50 ms.
       The owner's late Step and Ack get its result; the lease is adopted. */
    Reset();PmicRegisters[0x910/2]=0x40;Lease=0xbeef;
    ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliTimeout && PmicOutstanding.Generation);
    ForceBusy[MtkPmicBrokerAck]=0;Old=PmicOutstanding.Generation;
    TimeUs+=MTK_PMIC_BROKER_STALE_US+1U;
    MtkPmicBrokerService(&Core,&BrokerIo,0);
    CHECK(Core.State==MtkPmicBrokerStateIdle && Core.KeyLeaseToken==Old);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Old &&
          !PmicOutstanding.Generation && PmicKeyLeaseToken==Old);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !Core.KeyLeaseToken);

    /* A release whose acknowledgement was kept out, then taken over: the
       retried release is answered from what was adopted, not run again. */
    Reset();Lease=0;
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk);
    ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliTimeout && PmicKeyLeaseToken==Lease &&
          !Core.KeyLeaseToken && PmicOutstanding.Generation);
    ForceBusy[MtkPmicBrokerAck]=0;
    TimeUs+=MTK_PMIC_BROKER_STALE_US+1U;
    MtkPmicBrokerService(&Core,&BrokerIo,0);
    Begins=OperationCalls[MtkPmicBrokerReleaseKeyLease];
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !PmicKeyLeaseToken &&
          !PmicOutstanding.Generation && OperationCalls[MtkPmicBrokerReleaseKeyLease]==Begins);
    CHECK(MtkSpmPmicPrmAcquireKeyIrqLease(&Lease)==MaliOk && Lease==Core.KeyLeaseToken);

    /* A key snapshot whose acknowledgement was kept out: the next read gets
       the captured status; it is never acknowledged on its own. */
    PmicRegisters[0x19e/2]=4;PmicRegisters[0x91c/2]=1;PmicRegisters[0x28/2]=2;
    ForceBusy[MtkPmicBrokerAck]=100000U;Snapshot.Generation=0xdead;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliTimeout &&
          Snapshot.Generation==0xdead && PmicOutstanding.Generation && !PmicKeySnapshotToken);
    ForceBusy[MtkPmicBrokerAck]=0;Writes=WriteCommandCount;
    CHECK(MtkSpmPmicPrmReadKeyIrqSnapshot(Lease,&Snapshot)==MaliOk &&
          Snapshot.Generation==Core.KeySnapshotToken && Snapshot.GroupStatus==1 &&
          Snapshot.TopStatus==2 && Core.KeySnapshotValid && WriteCommandCount==Writes &&
          !PmicOutstanding.Generation && !PmicKeySnapshotAdopted);
    /* An acknowledgement whose own Ack was kept out is not sent twice. */
    ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliTimeout && Core.KeySnapshotValid &&
          Core.State==MtkPmicBrokerStateDone && PmicOutstanding.Generation==Core.Generation &&
          WriteCommandCount==Writes+1 && PmicKeySnapshotToken==Snapshot.Generation);
    ForceBusy[MtkPmicBrokerAck]=0;
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk && WriteCommandCount==Writes+1 &&
          !PmicKeySnapshotToken && PmicKeyAckedToken==Snapshot.Generation);
    CHECK(MtkSpmPmicPrmAckKeyIrqSnapshot(&Snapshot)==MaliOk && WriteCommandCount==Writes+1);
    CHECK(MtkSpmPmicPrmReleaseKeyIrqLease(Lease)==MaliOk && !Core.KeyLeaseToken);

    /* A gauge grant still current at the next call: acknowledged, then
       given back, since no caller holds it; the new request gets a fresh one. */
    Reset();ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmAcquireGaugeLease(&Gauge)==MaliTimeout && !Gauge &&
          Core.GaugeLeaseToken && PmicOutstanding.Generation==Core.GaugeLeaseToken);
    ForceBusy[MtkPmicBrokerAck]=0;Old=Core.GaugeLeaseToken;
    CHECK(MtkSpmPmicPrmAcquireGaugeLease(&Gauge)==MaliOk && Gauge && Gauge!=Old &&
          Core.GaugeLeaseToken==Gauge && OperationCalls[MtkPmicBrokerReleaseGaugeLease]==1 &&
          !PmicOutstanding.Generation);
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Gauge)==MaliOk && !Core.GaugeLeaseToken);
    /* A grant nobody acknowledged for 50 ms is withdrawn by the firmware:
       the next call drops the record and asks again. */
    Reset();ForceBusy[MtkPmicBrokerAck]=100000U;
    CHECK(MtkSpmPmicPrmAcquireGaugeLease(&Gauge)==MaliTimeout && PmicOutstanding.Generation);
    ForceBusy[MtkPmicBrokerAck]=0;Old=Core.GaugeLeaseToken;
    TimeUs+=MTK_PMIC_BROKER_STALE_US+1U;
    MtkPmicBrokerService(&Core,&BrokerIo,0);
    CHECK(!Core.GaugeLeaseToken && Core.State==MtkPmicBrokerStateIdle);
    Gauge=0;
    CHECK(MtkSpmPmicPrmAcquireGaugeLease(&Gauge)==MaliOk && Gauge && Gauge!=Old &&
          !OperationCalls[MtkPmicBrokerReleaseGaugeLease] && !PmicOutstanding.Generation);
    /* A gauge read faulted by a WACS2 that stays busy: the fault cannot
       close yet, so it is recorded; once WACS2 is idle the next call closes
       it and runs. */
    Fsm=2;Value=0xa55a;
    CHECK(MtkSpmPmicPrmGaugeRead16(Gauge,0x0D0AU,&Value)==MaliTimeout && Value==0xa55a &&
          Core.State==MtkPmicBrokerStateFault && PmicOutstanding.Generation==Core.Generation);
    Old=Core.Generation;
    /* Still busy: the next call cannot close it, starts nothing, and the
       record stays. */
    Invokes=OperationCalls[MtkPmicBrokerBeginGaugeRead];
    CHECK(MtkSpmPmicPrmGaugeRead16(Gauge,0x0D0AU,&Value)==MaliBusy && Value==0xa55a &&
          PmicOutstanding.Generation==Old && PmicOutstanding.Attempts==1 &&
          OperationCalls[MtkPmicBrokerBeginGaugeRead]==Invokes);
    Fsm=0;PmicRegisters[0x0D0AU/2U]=0x0010U;
    CHECK(MtkSpmPmicPrmGaugeRead16(Gauge,0x0D0AU,&Value)==MaliOk && Value==0x0010U &&
          !PmicOutstanding.Generation && Core.Generation==Old+1);
    Releases=OperationCalls[MtkPmicBrokerReleaseGaugeLease];
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Gauge)==MaliOk &&
          OperationCalls[MtkPmicBrokerReleaseGaugeLease]==Releases+1);
    /* A release whose answer was lost is confirmed by the firmware. */
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Gauge)==MaliOk);
    CHECK(MtkSpmPmicPrmReleaseGaugeLease(Gauge+1)==MaliInvalid);

}

/* A battery restore or gauge cleanup that could not be verified stays
   pending with its lease; the next battery call completes it, then runs.
   Reads stay refused only while it is pending. */
static void BatteryRestoreRecovery(void) {
    uint16_t Sample=0xA55AU,Raw=0,Trim[6]={0};
    int32_t Temperature=0,Expected=0;
    uint64_t Lease;
    ULONG Requests;

    /* BIF control restore lost once. */
    Reset();PmicRegisters[0x0FA8U/2U]=0x0002U;
    DropWriteAddress=0x0FA8U;DropWriteValue=0x0002U;DropWriteCount=1;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcBifVoltage,&Sample)==MaliFault &&
          Sample==0xA55AU && PmicBatteryBifRestoreFault && PmicBatteryBifSaved==0x0002U &&
          PmicBatteryRetainedLease && Core.GaugeLeaseToken==PmicBatteryRetainedLease &&
          PmicRegisters[0x0FA8U/2U]==0U);
    CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample)==MaliOk &&
          Sample==0x1234U && !PmicBatteryBifRestoreFault && !PmicBatteryRetainedLease &&
          PmicRegisters[0x0FA8U/2U]==0x0002U && !Core.GaugeLeaseToken);
    /* Lost twice: the second call refuses to sample and keeps it pending. */
    Reset();PmicRegisters[0x0FA8U/2U]=0x0002U;Sample=0xA55AU;
    DropWriteAddress=0x0FA8U;DropWriteValue=0x0002U;DropWriteCount=2;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcBifVoltage,&Sample)==MaliFault);
    Lease=PmicBatteryRetainedLease;Requests=AdcRequestWrites;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample)==MaliFault &&
          Sample==0xA55AU && AdcRequestWrites==Requests && PmicBatteryBifRestoreFault &&
          PmicBatteryRetainedLease==Lease && Core.GaugeLeaseToken==Lease &&
          OperationCalls[MtkPmicBrokerAcquireGaugeLease]==1);
    CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample)==MaliOk &&
          Sample==0x1234U && !PmicBatteryBifRestoreFault && !Core.GaugeLeaseToken &&
          PmicRegisters[0x0FA8U/2U]==0x0002U);

    /* OTP read select left on, and a clock gate left off. */
    Reset();PmicRegisters[0x012aU/2U]=0x14U;PmicRegisters[0x010cU/2U]=0xb0U;
    DropWriteAddress=PMIC_OTP_READ_ENABLE;DropWriteValue=0U;DropWriteCount=1;
    CHECK(MtkSpmPmicPrmReadThermalSite(1,&Raw,Trim)==MaliFault &&
          PmicBatteryTrimRestoreFault && PmicBatteryOtpRestore && PmicBatteryRetainedLease &&
          PmicRegisters[PMIC_OTP_READ_ENABLE/2U]==1U && PmicRegisters[0x012aU/2U]==0x14U);
    CHECK(MtkSpmPmicPrmReadThermalSite(1,&Raw,NULL)==MaliOk && Raw==0x601U &&
          !PmicBatteryTrimRestoreFault && !PmicBatteryOtpRestore && !PmicBatteryRetainedLease &&
          !PmicRegisters[PMIC_OTP_READ_ENABLE/2U] && !Core.GaugeLeaseToken);
    Reset();PmicRegisters[0x012aU/2U]=0x14U;PmicRegisters[0x010cU/2U]=0xb0U;
    DropWriteAddress=0x012cU;DropWriteValue=0x0004U;DropWriteCount=1;
    CHECK(MtkSpmPmicPrmReadThermalSite(2,&Raw,Trim)==MaliFault &&
          PmicBatteryTrimRestoreFault && PmicBatteryGateRestore[0]==0x0004U &&
          !PmicBatteryGateRestore[1] && PmicRegisters[0x012aU/2U]==0x10U &&
          PmicRegisters[0x010cU/2U]==0xb0U && PmicBatteryRetainedLease);
    CHECK(MtkSpmPmicPrmReadThermalSite(2,&Raw,NULL)==MaliOk && Raw==0x602U &&
          !PmicBatteryTrimRestoreFault && !PmicBatteryGateRestore[0] &&
          PmicRegisters[0x012aU/2U]==0x14U && !Core.GaugeLeaseToken);

    /* A gauge current snapshot whose stock cleanup failed: the next call
       finishes the cleanup (post_gauge_update) and the gauge works again. */
    Reset();PmicRegisters[0x0D8AU/2U]=0x3456U;PmicRegisters[0x0FA8U/2U]=2U;
    CHECK(MtkGaugeBatteryTemperature(0x05ABU,0x0B00U,0x3456U,&Expected)==MtkGaugeOk);
    DropWriteAddress=0x0D0AU;DropWriteValue=0x8008U;DropWriteCount=1;
    CHECK(MtkSpmPmicPrmReadBatteryTemperatureDeciC(&Temperature)==MaliFault &&
          PmicBatteryGaugeCore.Quarantined && PmicBatteryGaugeCore.Owned &&
          PmicBatteryRetainedLease && Core.GaugeLeaseToken==PmicBatteryRetainedLease &&
          PmicRegisters[0x0D0AU/2U]==0x8001U && !PmicBatteryCurrentContext.LeaseToken);
    CHECK(MtkSpmPmicPrmReadBatteryTemperatureDeciC(&Temperature)==MaliOk &&
          Temperature==Expected && !PmicBatteryGaugeCore.Quarantined &&
          !PmicBatteryGaugeCore.Owned && !PmicBatteryRetainedLease &&
          PmicRegisters[0x0D0AU/2U]==0U && !Core.GaugeLeaseToken);
    /* A current read whose lease release ran but was not confirmed: the
       firmware no longer knows the lease; the next call gives it back,
       cleans up under a fresh lease and reads. */
    Reset();PmicRegisters[0x0D8AU/2U]=0x4567U;Raw=0xA55AU;
    InvokeStatusOperation=MtkPmicBrokerReleaseGaugeLease;InvokeStatusOnce=1;InvokeStatus=STATUS_TIMEOUT;
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliFault && Raw==0xA55AU &&
          PmicBatteryGaugeCore.Quarantined && PmicBatteryCurrentContext.LeaseToken &&
          !Core.GaugeLeaseToken);
    CHECK(MtkSpmPmicPrmReadBatteryCurrentRaw(&Raw)==MaliOk && Raw==0x4567U &&
          !PmicBatteryGaugeCore.Quarantined && !PmicBatteryGaugeCore.Owned &&
          !PmicBatteryRetainedLease && !PmicBatteryCurrentContext.LeaseToken &&
          !Core.GaugeLeaseToken && PmicRegisters[0x0D0AU/2U]==0U);
    /* Busy elsewhere while pending: nothing sampled, still pending. */
    Reset();PmicRegisters[0x0FA8U/2U]=0x0002U;Sample=0xA55AU;
    DropWriteAddress=0x0FA8U;DropWriteValue=0x0002U;DropWriteCount=1;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcBifVoltage,&Sample)==MaliFault);
    ForceBusy[MtkPmicBrokerBeginGaugeWrite]=100000U;Requests=AdcRequestWrites;
    CHECK(TestAdcRaw(MtkPmicBatteryAdcVoltage,&Sample)==MaliBusy &&
          PmicBatteryBifRestoreFault && AdcRequestWrites==Requests);
    ForceBusy[MtkPmicBrokerBeginGaugeWrite]=0;
    CHECK(MtkSpmPmicPrmReadBatteryVoltageMv(&Sample)==MaliOk && !PmicBatteryBifRestoreFault &&
          !PmicBatteryRetainedLease && !Core.GaugeLeaseToken);
}
static void ModemBootRailsTransaction(void)
{
    /* The modem start waits out a Query and a Begin the firmware refuses. */
    for(ULONG I=0;I<3;I++) {
        Reset();
        PmicRegisters[0x15a6U/2U]=0xa928U;
        PmicRegisters[0x1bf8U/2U]=0x8580U;
        if(I==1)ForceBusy[MtkPmicBrokerQuery]=ForceBusy[MtkPmicBrokerBeginModemBootRails]=150U;
        if(I==2) {
            PrmRefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
            PrmRefuseOperation=MtkPmicBrokerQuery;PrmRefuseInvoke=5;
        }
        CHECK(MtkSpmPmicPrmSetModemBootRails()==MaliOk);
        CHECK(PmicRegisters[0x15a6U/2U]==0xa934U && PmicRegisters[0x1bf8U/2U]==0x85b4U);
        CHECK(WriteCommandCount==2 && WriteCommandAddresses[0]==0x15a6U &&
              WriteCommandAddresses[1]==0x1bf8U && TimeUs>=2000U);
        CHECK(GetCalls==1 && Core.State==MtkPmicBrokerStateIdle);
    }
}

int TestMain(void) {
    ModemBootRailsTransaction();
    /* Every group runs; the first failing line is the result. */
    PrmNotRun();
    BusyTraceBoundaries();
    GaugeReleaseContention();
    BatteryCurrentPrmApi();
    BatteryCurrentStockUnitsApi();
    BatteryTemperatureTransaction();
    ThermalSiteTransaction();
    SlowConversions();
    BatteryVoltageTransaction();
    BatterySnapshotTransaction();
    AccdetConfig();AccdetStateSnapshots();AccdetTrimSnapshots();
    AccdetAdcSnapshots();
    BatteryAdcSnapshots();
    GaugeCurrentSnapshot();
    SuccessfulTransfers();
    PowerButtonReadOnly();
    JobBudgets();
    SharedBusyAndAddressPolicy();
    InterfaceFailures();
    MalformedAndTimeout();
    ResumeAfterSlowWrap();
    KeyIrqLeaseTransactions();
    KeyIrqSiblingAndLocalTokens();
    KeyIrqFailures();
    KeyIrqFirmwareRestart();
    OutstandingJobs();
    BatteryRestoreRecovery();
    return (int)Failure;
}

#if defined(MTK_PMIC_PRM_HOST_TEST)
int main(void) {
    int Status=TestMain();
    if(Status!=0) {
        printf("MtkSpmPmicPrmTest failed at line %d",Status);
        return 1;
    }
    printf("MtkSpmPmicPrmTest passed, checks=%u",(unsigned)MtkSpmPmicPrmAssertionCount);
    return 0;
}
#endif
