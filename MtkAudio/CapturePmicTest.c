// SPDX-License-Identifier: BSD-2-Clause-Patent
/* The shared PMIC lease client (Windows/MtkSpm/PmicLease.c) with the audio
 * capture, headphone and duplex leases against the firmware broker core (MtkPmicBroker.c)
 * over a WACS model, with the PRM wrapper's Busy rule (MtkUfsPrm.c: a Busy
 * answer restores the input). Only the kernel entry points are mocked. The
 * module lock and its waits belong to the provider (MtkSpm/PrmSessionTest.c). */
#include <stdio.h>
#include <stdlib.h>
#include <Library/MtkPmicBroker.h>
#include <ntddk.h>
#include <prminterface.h>
#include "CaptureUplink.h"
static KIRQL ModelIrql(VOID);
static ULONGLONG ModelTime(PULONG64 Counter);
static VOID ModelStall(ULONG Us);
static NTSTATUS ModelDelay(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval);
static NTSTATUS ModelGetInterface(ULONG Version,PPRM_INTERFACE Interface);
#define KeGetCurrentIrql ModelIrql
#define KeQueryInterruptTimePrecise ModelTime
#define KeStallExecutionProcessor ModelStall
#define KeDelayExecutionThread ModelDelay
#define ExGetPrmInterface ModelGetInterface
#include "../MtkSpm/PmicLease.c"
static unsigned Allocations,Frees,FailAllocation;
PVOID ExAllocatePool2(ULONGLONG Flags,size_t Bytes,ULONG Tag){
  if(Flags!=POOL_FLAG_NON_PAGED||(Tag!=0x43433754u&&Tag!=0x70683754u&&Tag!=0x77633754u)||!Bytes)abort();
  if(FailAllocation){--FailAllocation;return NULL;}
  ++Allocations;return calloc(1,Bytes);
}
VOID ExFreePoolWithTag(PVOID P,ULONG Tag){if(!P||(Tag!=0x43433754u&&Tag!=0x70683754u&&Tag!=0x77633754u))abort();++Frees;free(P);}
/* The provider (MtkSpm/PmicService.c) runs a lease call inside one PRM run.
 * While Windows keeps PRM closed nothing runs: early boot without a lease, a
 * hard failure with one. */
static BOOLEAN PrmClosed;
static NTSTATUS ProviderAcquire(MTK_PMIC_LEASE *P,MTK_PMIC_LEASE_KIND Kind,ULONG Flags){
  return PrmClosed?STATUS_PRM_INTERFACE_INACCESSIBLE:MtkPmicLeaseAcquire(P,Kind,Flags);
}
static NTSTATUS ProviderRelease(MTK_PMIC_LEASE *P){
  return PrmClosed&&P->Lease?STATUS_DEVICE_NOT_READY:MtkPmicLeaseRelease(P);
}
#define MtkPmicLeaseAcquire ProviderAcquire
#define MtkPmicLeaseRelease ProviderRelease
#include "AudioCodecPower.c"
#include "CaptureCodec.c"
#include "HeadphoneCodec.c"
#define CHECK(X) do{if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);exit(1);}}while(0)

VOID KeInitializeMutex(KMUTEX *M,ULONG Level){CHECK(M&&Level==0);M->Held=0;}
NTSTATUS KeWaitForSingleObject(PVOID M,ULONG Reason,KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Timeout){
  CHECK(M&&Reason==Executive&&Mode==KernelMode&&!Alertable&&!Timeout&&!((KMUTEX *)M)->Held);
  ((KMUTEX *)M)->Held=1;return STATUS_SUCCESS;
}
LONG KeReleaseMutex(KMUTEX *M,BOOLEAN Wait){CHECK(M&&M->Held&&!Wait);M->Held=0;return 0;}

static MTK_PMIC_BROKER Broker;
static MTK_PMIC_LEASE Pmic;
static uint16_t Registers[0x8000];
static unsigned Channel,Data,Response,Writes,Invocations,Pauses;
static unsigned IgnoreWrite,LoseOperation,OtherOwned,FailStatusRead,FailStepStatusRead,Legacy,RefuseInvoke;
static unsigned RefuseOperation,BusyQuery,RejectDuplex;
static NTSTATUS RefuseStatus;
static ULONGLONG Time;
static KIRQL Irql;
static const GUID Handler=MTK_PMIC_PRM_HANDLER_GUID;

static MTK_PMIC_BROKER_IO_STATUS WacsRead(void *C,uint32_t Offset,uint32_t *Value){
  CHECK(C==&Broker);
  switch(Offset){
  case 0:*Value=1;break;
  case 0x8A8:if(FailStatusRead){--FailStatusRead;return MtkPmicBrokerIoFailed;}if(FailStepStatusRead&&Channel){--FailStepStatusRead;return MtkPmicBrokerIoFailed;}*Value=0x8000U | (Channel<<1);break;
  case 0x894:*Value=Response;break;
  default:CHECK(0);return MtkPmicBrokerIoFailed;
  }
  return MtkPmicBrokerIoOk;
}
static MTK_PMIC_BROKER_IO_STATUS WacsWrite(void *C,uint32_t Offset,uint32_t Value){
  /* The PRM wrapper's final gate: no write outside the audio allowlist. */
  CHECK(C==&Broker&&MtkPmicBrokerWacsWriteAllowed(&Broker,Offset,Value));
  if(Offset==0x884){CHECK(!Channel&&Value<=0xFFFF);Data=Value;}
  else if(Offset==0x8A4){CHECK(Channel==6&&Value==1);Channel=0;}
  else{
    CHECK(Offset==0x880&&!Channel);
    unsigned Address=Value&0xFFFF;
    CHECK(Address<0x8000);
    if(Value&0x20000000U){
      ++Writes;
      CHECK((Broker.AudioLeaseVersion!=MTK_PMIC_BROKER_VERSION_HEADPHONE &&
             MtkPmicBrokerAudioAddressAllowed(Address)) ||
            (Broker.AudioLeaseVersion!=MTK_PMIC_BROKER_VERSION_AUDIO &&
             MtkPmicBrokerHeadphoneAddressAllowed(Address)));
      if(Address!=IgnoreWrite)Registers[Address]=(uint16_t)Data;
    }else{Channel=6;Response=Registers[Address];}
  }
  return MtkPmicBrokerIoOk;
}
static uint64_t WacsUs(void *C){CHECK(C==&Broker);return Time/10U;}
static NTSTATUS ModelQuery(LPGUID Guid,PBOOLEAN Present){
  CHECK(!memcmp(Guid,&Handler,sizeof *Guid));
  *Present=TRUE;return STATUS_SUCCESS;
}
static NTSTATUS ModelInvoke(LPGUID Guid,PVOID Buffer,ULONG Reserved,PULONG64 EfiStatus){
  CHECK(!memcmp(Guid,&Handler,sizeof *Guid)&&!Reserved&&Irql==PASSIVE_LEVEL);
  MTK_PMIC_BROKER_REQUEST *Request=Buffer,Input=*Request;
  if(RefuseInvoke&&Request->Operation==RefuseOperation){--RefuseInvoke;return RefuseStatus;}
  MTK_PMIC_BROKER_IO Io={&Broker,WacsRead,WacsWrite,WacsUs};
  ++Invocations;*EfiStatus=0;
  if(Legacy||(RejectDuplex&&Request->Version==MTK_PMIC_BROKER_VERSION_AUDIO_DUPLEX))Request->Result=MtkPmicBrokerResultInvalid;
  else if(BusyQuery&&Request->Operation==MtkPmicBrokerQuery){--BusyQuery;Request->Result=MtkPmicBrokerResultBusy;}
  else{
    int Other=OtherOwned?(--OtherOwned,1):0;
    if(MtkPmicBrokerHandle(&Broker,&Io,Other,Request)==MtkPmicBrokerResultBusy){
      *Request=Input;Request->Result=MtkPmicBrokerResultBusy;
    }
  }
  if(LoseOperation&&LoseOperation==Input.Operation){LoseOperation=0;return STATUS_IO_DEVICE_ERROR;}
  return STATUS_SUCCESS;
}
/* MtkPrmScopedInterface: the run holds the module lock, the client cannot. */
static NTSTATUS ModelGetInterface(ULONG Version,PPRM_INTERFACE Interface){
  CHECK(Version==PRM_INTERFACE_V1&&!PrmClosed);
  *Interface=(PRM_INTERFACE){Version,NULL,NULL,ModelInvoke,ModelQuery};
  return STATUS_SUCCESS;
}
static KIRQL ModelIrql(VOID){return Irql;}
static ULONGLONG ModelTime(PULONG64 Counter){*Counter=Time;return Time;}
static VOID ModelStall(ULONG Us){CHECK(Us>0&&Us<=300U);Time+=(ULONGLONG)Us*10U;}
static NTSTATUS ModelDelay(KPROCESSOR_MODE Mode,BOOLEAN Alertable,PLARGE_INTEGER Interval){
  CHECK(Mode==KernelMode&&!Alertable&&Interval&&Interval->QuadPart<0&&Irql==PASSIVE_LEVEL);
  ++Pauses;Time+=(ULONGLONG)-Interval->QuadPart;return STATUS_SUCCESS;
}
/* Codec uplink powered down, as mt6358_codec_init_reg leaves it. */
static void Reset(void){
  MtkPmicBrokerInitialize(&Broker);
  memset(Registers,0,sizeof Registers);memset(&Pmic,0,sizeof Pmic);
  Registers[0x2422]=0x0010;Registers[0x220C]=0x0006;Registers[0x2292]=0x00AD;Registers[0x22CC]=0x3000;
  Registers[0x1AC4]=0x0001;Registers[0x0030]=0x0FF0;
  /* Neighbouring fields owned by others must survive every write. */
  Registers[0x0088]|=0x0FFF;Registers[0x07AC]|=0xDFFF;Registers[0x2292]|=0xFF00;Registers[0x22CC]|=0x00FF;
  Registers[0x2422]|=0xFFC0;Registers[0x2424]|=0xDAFF;Registers[0x220C]|=0xFFF9;
  Channel=Data=Response=Writes=Invocations=Pauses=0;
  IgnoreWrite=LoseOperation=OtherOwned=FailStatusRead=FailStepStatusRead=Legacy=RefuseInvoke=0;
  RefuseOperation=BusyQuery=RejectDuplex=0;RefuseStatus=STATUS_SUCCESS;PrmClosed=FALSE;Irql=PASSIVE_LEVEL;
}
static int32_t AfeUpdate(void *C,uint32_t O,uint32_t M,uint32_t V,uint32_t Verify){
  (void)O;(void)M;(void)V;(void)Verify;CHECK(C==&Pmic);return 0;
}
static int32_t PmicUpdate(void *C,uint32_t A,uint32_t M,uint32_t V){return MtkPmicLeaseWrite(C,A,M,V);}
static int32_t PmicRead(void *C,uint32_t A,uint32_t *V){
  ULONG Value=0;NTSTATUS S=MtkPmicLeaseRead(C,A,&Value);*V=Value;return S;
}
static void UplinkSleep(void *C,uint32_t Us){CHECK(C==&Pmic);Time+=(ULONGLONG)Us*10U;}
static const MTK_CAPTURE_UPLINK_IO Uplink={&Pmic,AfeUpdate,PmicUpdate,PmicRead,UplinkSleep};

static void HeadphoneSessions(void){
  MTK_HEADPHONE_CODEC *Headphone=NULL;
  Reset();
  Legacy=1;
  CHECK(MtkHeadphoneCodecOpen(NULL,&Headphone)==STATUS_NOT_SUPPORTED);
  CHECK(!Headphone&&!Broker.AudioLeaseToken&&!Writes);
  Legacy=0;
  Broker.AudioLeaseToken=99;
  ULONGLONG Before=Time;
  CHECK(MtkHeadphoneCodecOpen(NULL,&Headphone)==STATUS_DEVICE_BUSY&&!Headphone&&Time==Before);
  CHECK(Broker.AudioLeaseToken==99&&!Writes);
  Broker.AudioLeaseToken=0;
  Registers[0x2408]=0x4000; /* Rest-of-word and protection policy are inherited. */
  Registers[0x242a]=0x1055; /* Analog trim must survive. */
  Registers[0x2394]=0x0060; /* v10 ACCDET analog discharge. */
  Registers[0x22b4]=0x81f7; /* Force RX protocol 1 while preserving TX fields. */
  Registers[0x220c]|=1;   /* v10 ACCDET clock is separate from audio clocks. */
  CHECK(MtkHeadphoneCodecOpen(NULL,&Headphone)==STATUS_SUCCESS&&Headphone->Pmic.Lease);
  CHECK(MtkPmicLeaseWrite(&Headphone->Pmic,0x2408,0x3000,0x3000)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Headphone->Pmic,0x242a,0xffff,0)==STATUS_INVALID_PARAMETER);
  CHECK(MtkHeadphoneCodecStart(Headphone)==STATUS_SUCCESS&&Headphone->Enabled&&Headphone->Touched);
  CHECK(Registers[0x2408]==0x4aff&&Registers[0x242a]==0x1055&&Registers[0x2394]==0x0061);
  CHECK((Registers[0x220c]&0x67)==1 && Registers[0x248c]==0x0912);
  CHECK((Registers[0x00d8]&0x0fff)==0x0249 && Registers[0x223e]==0x002c && Registers[0x2240]==0);
  CHECK(Registers[0x22b4]==0x14);
  CHECK((Registers[0x228a]&1)==1 && (Registers[0x2288]&1)==1 && Pauses>=40);
  CHECK(MtkHeadphoneCodecClose(Headphone)==STATUS_INVALID_DEVICE_STATE);
  CHECK(MtkHeadphoneCodecStop(Headphone)==STATUS_SUCCESS&&!Headphone->Enabled&&!Headphone->Touched);
  CHECK(Registers[0x2408]==0x4000&&Registers[0x242a]==0x1055&&Registers[0x2394]==0x0060);
  CHECK((Registers[0x220c]&0x67)==0x67 && Registers[0x248c]==0x0f9f);
  CHECK((Registers[0x228a]&1)==0 && (Registers[0x2288]&1)==0 && (Registers[0x2240]&1)==1);
  CHECK(MtkHeadphoneCodecClose(Headphone)==STATUS_SUCCESS&&!Broker.AudioLeaseToken);

  Reset();Registers[0x2408]=0x800;
  CHECK(MtkHeadphoneCodecOpen(NULL,&Headphone)==STATUS_SUCCESS);
  CHECK(MtkHeadphoneCodecStart(Headphone)==STATUS_DEVICE_BUSY&&!Headphone->Touched&&!Writes);
  CHECK(MtkHeadphoneCodecClose(Headphone)==STATUS_SUCCESS);

  Reset();IgnoreWrite=0x223e;
  CHECK(MtkHeadphoneCodecOpen(NULL,&Headphone)==STATUS_SUCCESS);
  CHECK(MtkHeadphoneCodecStart(Headphone)==STATUS_IO_DEVICE_ERROR&&!Headphone->Enabled&&Headphone->Touched);
  CHECK(!(Registers[0x2408]&0x0f00)&&!Headphone->Pmic.Uncertain);
  IgnoreWrite=0;
  CHECK(MtkHeadphoneCodecStop(Headphone)==STATUS_SUCCESS&&!Headphone->Touched);
  CHECK(!(Registers[0x2408]&0x0fff)&&(Registers[0x2240]&1));
  CHECK(MtkHeadphoneCodecClose(Headphone)==STATUS_SUCCESS);

  /* A disable write whose reply is lost does not stop the hard disable: the
   * next write settles it and every later step still runs. */
  Reset();IgnoreWrite=0x223e;
  CHECK(MtkHeadphoneCodecOpen(NULL,&Headphone)==STATUS_SUCCESS);
  CHECK(MtkHeadphoneCodecStart(Headphone)==STATUS_IO_DEVICE_ERROR&&Headphone->Touched);
  CHECK((Registers[0x07ac]&0x2000)&&!(Registers[0x2422]&0x10));
  IgnoreWrite=0;
  RefuseOperation=MtkPmicBrokerStep;RefuseInvoke=1;RefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  CHECK(MtkHeadphoneCodecStop(Headphone)==STATUS_IO_DEVICE_ERROR&&Headphone->Touched);
  CHECK(!Headphone->Pmic.Uncertain&&!(Registers[0x07ac]&0x2000)&&(Registers[0x2422]&0x10)&&
        (Registers[0x220c]&0x66)==0x66&&(Registers[0x2240]&1));
  CHECK(MtkHeadphoneCodecStop(Headphone)==STATUS_SUCCESS&&!Headphone->Touched);
  CHECK(!(Registers[0x2408]&0x0fff));
  CHECK(MtkHeadphoneCodecClose(Headphone)==STATUS_SUCCESS&&!Broker.AudioLeaseToken);
}

typedef struct {
  MTK_CAPTURE_CODEC *Capture;
  BOOLEAN Gate,FailAddaOn;
  unsigned AddaSets,AddaClears;
} DUPLEX_MODEL;

static NTSTATUS DuplexAdda(void *Context,MTK_CODEC_ADDA_ACTION Action,BOOLEAN *On){
  DUPLEX_MODEL *M=Context;
  if(Action==MtkCodecAddaRead){CHECK(On);*On=M->Gate;return STATUS_SUCCESS;}
  CHECK(!On);
  M->Gate=Action==MtkCodecAddaOn;
  if(M->Gate){
    ++M->AddaSets;
    if(M->FailAddaOn){M->FailAddaOn=FALSE;return STATUS_IO_DEVICE_ERROR;}
  }else ++M->AddaClears;
  return STATUS_SUCCESS;
}
static int32_t DuplexAfe(void *Context,uint32_t Address,uint32_t Mask,uint32_t Data,uint32_t Verify){
  DUPLEX_MODEL *M=Context;
  (void)Data;(void)Verify;
  if(Address==0x124 && Mask&1)CHECK(M->Gate && MtkCaptureCodecShared(M->Capture));
  return STATUS_SUCCESS;
}
static int32_t DuplexWrite(void *Context,uint32_t A,uint32_t M,uint32_t V){
  DUPLEX_MODEL *Model=Context;return MtkCaptureCodecUpdate(Model->Capture,A,M,V);
}
static int32_t DuplexRead(void *Context,uint32_t A,uint32_t *V){
  DUPLEX_MODEL *Model=Context;return MtkCaptureCodecRead(Model->Capture,A,V);
}
static void DuplexSleep(void *Context,uint32_t Us){
  CHECK(Context);Time+=(ULONGLONG)Us*10U;
}
static void DuplexSessions(void){
  for(unsigned Order=0;Order<8;++Order){
    Reset();Registers[0x23a0]=0x0a0a;Registers[0x239c]=0x0064;
    const MTK_CAPTURE_INPUT Input=(Order&4)?MtkCaptureInputHeadset:MtkCaptureInputBuiltIn;
    Registers[0x2394]|=0x62; /* Active ACCDET discharge; CLKSQ inherited gated. */
    Registers[0x2292]|=0x0040;
    Registers[0x220c]|=0x0060;
    uint16_t Snapshot[0x8000];
    memcpy(Snapshot,Registers,sizeof Snapshot);
    DUPLEX_MODEL M={0};
    /* Include the case of a borrowed ADDA gate (firmware already set it). */
    M.Gate=((Order&3)==3);
    MTK_AUDIO_CODEC_POWER *Owner=NULL;
    MTK_HEADPHONE_CODEC *Hp=NULL;
    const MTK_CAPTURE_UPLINK_IO Io={&M,DuplexAfe,DuplexWrite,DuplexRead,DuplexSleep};
    CHECK(MtkAudioCodecPowerCreate(&Owner,DuplexAdda,&M)==STATUS_SUCCESS);
    for(unsigned I=0;I<2;++I){
      if(I==(Order&1)){
        CHECK(MtkCaptureCodecOpen(Owner,&M.Capture)==STATUS_SUCCESS && MtkCaptureCodecShared(M.Capture));
        CHECK(MtkCaptureUplinkPowerUpForInput(&Io,Input).Code==MtkCaptureUplinkOk);
      }else{
        CHECK(MtkHeadphoneCodecOpen(Owner,&Hp)==STATUS_SUCCESS && MtkHeadphoneCodecShared(Hp));
        CHECK(MtkHeadphoneCodecStart(Hp)==STATUS_SUCCESS);
      }
      CHECK(Registers[0x2288]&1);
      CHECK(M.Gate&&Broker.AudioLeaseVersion==MTK_PMIC_BROKER_VERSION_AUDIO_DUPLEX);
    }
    CHECK(Registers[0x228e]==1 && (Registers[0x2408]&0x0fff)==0xaff);
    CHECK(Registers[0x239c]==(Input==MtkCaptureInputHeadset?0x0065:0x0064));
    CHECK((Registers[0x2394]&0x63)==0x61);
    CHECK(MtkAudioCodecPowerDestroy(Owner)==STATUS_DEVICE_BUSY);
    for(unsigned I=0;I<2;++I){
      if(I==((Order>>1)&1)){
        CHECK(MtkCaptureUplinkPowerDownForInput(&Io,Input).Code==MtkCaptureUplinkOk);
        CHECK(MtkCaptureCodecClose(M.Capture)==STATUS_SUCCESS);
        if(!I)CHECK((Registers[0x2408]&0x0fff)==0xaff);
      }else{
        CHECK(MtkHeadphoneCodecStop(Hp)==STATUS_SUCCESS);
        CHECK(MtkHeadphoneCodecClose(Hp)==STATUS_SUCCESS);
        if(!I){
          CHECK(Registers[0x228e]==1);
          if(Input==MtkCaptureInputHeadset)CHECK(Registers[0x239c]==0x0065);
          else CHECK(Registers[0x239a]==0x21);
        }
      }
      if(!I)CHECK(M.Gate&&(Registers[0x2288]&1));
    }
    CHECK(!Broker.AudioLeaseToken);
    CHECK(M.Gate==((Order&3)==3)&&M.AddaSets==(unsigned)((Order&3)!=3)&&M.AddaClears==M.AddaSets);
    CHECK(Registers[0x239c]==0x0064);
    CHECK(Registers[0x2394]==Snapshot[0x2394]&&Registers[0x2288]==Snapshot[0x2288]&&
          Registers[0x2422]==Snapshot[0x2422]&&Registers[0x07ac]==Snapshot[0x07ac]&&
          Registers[0x2292]==Snapshot[0x2292]&&Registers[0x220c]==Snapshot[0x220c]);
    CHECK(MtkAudioCodecPowerDestroy(Owner)==STATUS_SUCCESS);
  }
  Reset();DUPLEX_MODEL F={0};MTK_AUDIO_CODEC_POWER *Owner=NULL;
  CHECK(MtkAudioCodecPowerCreate(&Owner,DuplexAdda,&F)==STATUS_SUCCESS);
  BOOLEAN Held,Shared;
  F.FailAddaOn=TRUE;
  CHECK(MtkAudioCodecAcquire(Owner,MtkCodecCapture,&Held,&Shared)==STATUS_IO_DEVICE_ERROR &&
        !Held&&!Shared&&!F.Gate&&F.AddaSets==1&&F.AddaClears==1&&!Broker.AudioLeaseToken);
  RejectDuplex=1;
  CHECK(MtkAudioCodecAcquire(Owner,MtkCodecCapture,&Held,&Shared)==STATUS_SUCCESS&&Held&&!Shared);
  CHECK(MtkAudioCodecAcquire(Owner,MtkCodecHeadphone,&Held,&Shared)==STATUS_DEVICE_BUSY&&!Held&&!Shared);
  CHECK(!F.Gate&&MtkAudioCodecRelease(Owner,MtkCodecCapture)==STATUS_SUCCESS);
  /* A failed power-up whose release is refused too keeps the handle, and the
   * power owner its lease, until the reap ends both. */
  RejectDuplex=0;F.FailAddaOn=TRUE;
  RefuseOperation=MtkPmicBrokerReleaseAudioLease;RefuseInvoke=1;RefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  CHECK(MtkCaptureCodecOpen(Owner,&F.Capture)==STATUS_IO_DEVICE_ERROR&&F.Capture&&!F.Gate&&Broker.AudioLeaseToken);
  CHECK(MtkAudioCodecPowerDestroy(Owner)==STATUS_DEVICE_BUSY);
  PrmClosed=TRUE;CHECK(MtkCaptureCodecReap(&F.Capture)==STATUS_DEVICE_NOT_READY&&F.Capture);
  PrmClosed=FALSE;CHECK(MtkCaptureCodecReap(&F.Capture)==STATUS_SUCCESS&&!F.Capture&&!Broker.AudioLeaseToken);
  CHECK(MtkAudioCodecPowerDestroy(Owner)==STATUS_SUCCESS);
}

/* A shared job whose outcome is not known yet (Begin accepted, the Step
 * reply lost) does not shut the paths out: the next lease call settles it. */
static void DuplexUncertain(void){
  Reset();
  DUPLEX_MODEL M={0};MTK_AUDIO_CODEC_POWER *Owner=NULL;MTK_HEADPHONE_CODEC *Hp=NULL;
  uint32_t Value=0;
  CHECK(MtkAudioCodecPowerCreate(&Owner,DuplexAdda,&M)==STATUS_SUCCESS);
  CHECK(MtkCaptureCodecOpen(Owner,&M.Capture)==STATUS_SUCCESS&&MtkCaptureCodecShared(M.Capture));
  RefuseOperation=MtkPmicBrokerStep;RefuseInvoke=1;RefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  CHECK(MtkCaptureCodecUpdate(M.Capture,0x2388,1,1)==STATUS_IO_DEVICE_ERROR&&Owner->Pmic.Uncertain);
  /* Joining sends nothing. */
  CHECK(MtkHeadphoneCodecOpen(Owner,&Hp)==STATUS_SUCCESS&&MtkHeadphoneCodecShared(Hp)&&Owner->Pmic.Uncertain);
  /* A read settles the left write first. */
  CHECK(MtkCaptureCodecRead(M.Capture,0x2388,&Value)==STATUS_SUCCESS&&(Value&1)&&
        !Owner->Pmic.Uncertain&&!Owner->Pmic.Outstanding);
  RefuseOperation=MtkPmicBrokerStep;RefuseInvoke=1;
  CHECK(MtkCaptureCodecUpdate(M.Capture,0x2388,1,0)==STATUS_IO_DEVICE_ERROR&&Owner->Pmic.Uncertain);
  /* So does an update. */
  CHECK(MtkCaptureCodecUpdate(M.Capture,0x238A,1,1)==STATUS_SUCCESS&&!Owner->Pmic.Uncertain&&
        !(Registers[0x2388]&1)&&(Registers[0x238A]&1));
  CHECK(MtkCaptureCodecUpdate(M.Capture,0x238A,1,0)==STATUS_SUCCESS);
  CHECK(MtkHeadphoneCodecClose(Hp)==STATUS_SUCCESS&&MtkCaptureCodecClose(M.Capture)==STATUS_SUCCESS);
  CHECK(MtkAudioCodecPowerDestroy(Owner)==STATUS_SUCCESS&&!Broker.AudioLeaseToken);
}

int main(void){
  HeadphoneSessions();
  DuplexSessions();
  DuplexUncertain();
  /* A whole capture session: lease, stock power-up and power-down, release. */
  Reset();
  uint16_t Before[0x8000];memcpy(Before,Registers,sizeof Before);
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_SUCCESS&&Pmic.Lease);
  CHECK(Broker.AudioLeaseToken==Pmic.Lease);
  Registers[0x23A0]=0x0A0A;
  MTK_CAPTURE_UPLINK_RESULT U=MtkCaptureUplinkPowerUp(&Uplink);
  CHECK(U.Code==MtkCaptureUplinkOk&&!U.Retoggled&&U.Rc==0x0A0A);
  CHECK(Registers[0x239A]==0x0021&&Registers[0x2388]==0x5441&&Registers[0x238A]==0x5441);
  CHECK(Registers[0x22CC]==0x31FF&&Registers[0x2292]==0xFF00&&Registers[0x00DE]==0x0249);
  CHECK(Registers[0x228E]==1&&Registers[0x2288]==1&&Registers[0x2394]==1&&Registers[0x07AC]==0xFFFF);
  CHECK(!Pmic.Uncertain);
  U=MtkCaptureUplinkPowerDown(&Uplink);
  CHECK(U.Code==MtkCaptureUplinkOk);
  /* Every codec field is back where it started. */
  for(unsigned A=0;A<0x8000;A++)CHECK(Registers[A]==Before[A]||A==0x23A0);
  unsigned Lease=(unsigned)Pmic.Lease;
  CHECK(MtkPmicLeaseRelease(&Pmic)==STATUS_SUCCESS&&!Pmic.Lease);
  CHECK(!Broker.AudioLeaseToken&&Broker.State==MtkPmicBrokerStateIdle);
  unsigned I0=Invocations;
  CHECK(MtkPmicLeaseRelease(&Pmic)==STATUS_SUCCESS&&Invocations==I0);
  /* A later session gets a fresh lease. */
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_SUCCESS&&Pmic.Lease>Lease);
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_DEVICE_BUSY);

  /* The broker keeps the uplink inside its allowlist. */
  unsigned W=Writes,I=Invocations;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2292,0x0010,0x0010)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2290,0x0001,0x0001)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x00DE,0xFFFF,0x0248)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x22CC,0xFF00,0x3200)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x1AC4,0x0001,0x0000)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x23A0,0x0001,0x0001)==STATUS_INVALID_PARAMETER);
  ULONG Value=0;
  CHECK(MtkPmicLeaseRead(&Pmic,0x2290,&Value)==STATUS_INVALID_PARAMETER);
  CHECK(Writes==W&&Invocations==I+7&&!Pmic.Uncertain);
  /* The client refuses malformed requests before any call. */
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0x0002)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0,0)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x10000,1,1)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x10000,0)==STATUS_INVALID_PARAMETER);
  CHECK(MtkPmicLeaseRead(&Pmic,0x2388,NULL)==STATUS_INVALID_PARAMETER);
  CHECK(Invocations==I+7);
  /* A no-op update reads but does not write. */
  W=Writes;CHECK(MtkPmicLeaseWrite(&Pmic,0x1AC4,1,1)==STATUS_SUCCESS&&Writes==W);
  /* Other WACS users: Busy is retried, the job completes. */
  OtherOwned=3;CHECK(MtkPmicLeaseWrite(&Pmic,0x2394,1,1)==STATUS_SUCCESS&&Registers[0x2394]==1);
  BusyQuery=0;RefuseOperation=MtkPmicBrokerBeginAudioWrite;RefuseInvoke=2;RefuseStatus=STATUS_PRM_CONCURRENT_OPERATION;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2394,1,0)==STATUS_SUCCESS&&Registers[0x2394]==0&&!RefuseInvoke);
  /* An inaccessible PRM interface is reported as such and nothing ran. */
  RefuseInvoke=1;RefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2394,1,1)==STATUS_PRM_INTERFACE_INACCESSIBLE&&!Pmic.Uncertain);
  /* A field that does not take the write: the broker reports it, the job is
   * acknowledged, and the client stays usable. */
  IgnoreWrite=0x2388;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0x0001)==STATUS_IO_DEVICE_ERROR&&!Pmic.Uncertain);
  CHECK(Broker.State==MtkPmicBrokerStateIdle);
  IgnoreWrite=0;CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0x0001)==STATUS_SUCCESS);
  CHECK(MtkPmicLeaseRead(&Pmic,0x2388,&Value)==STATUS_SUCCESS&&(Value&1));
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0)==STATUS_SUCCESS);
  /* Only at PASSIVE_LEVEL. */
  Irql=DISPATCH_LEVEL;I=Invocations;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,1,1)==STATUS_INVALID_PARAMETER&&
        MtkPmicLeaseRead(&Pmic,0x2388,&Value)==STATUS_INVALID_PARAMETER&&
        MtkPmicLeaseRelease(&Pmic)==STATUS_INVALID_PARAMETER&&Invocations==I);
  Irql=PASSIVE_LEVEL;
  CHECK(MtkPmicLeaseRelease(&Pmic)==STATUS_SUCCESS);
  /* Without a lease nothing reaches the broker. */
  I=Invocations;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,1,1)==STATUS_DEVICE_NOT_READY&&Invocations==I);

  /* A job whose answer was lost: nothing stays held. The broker finishes
   * the job once its owner is gone, and the next job runs after it. */
  Reset();
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_SUCCESS);
  LoseOperation=MtkPmicBrokerBeginAudioWrite;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0x0001)==STATUS_IO_DEVICE_ERROR&&!Pmic.Uncertain&&
        Broker.State==MtkPmicBrokerStatePending);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0)==STATUS_SUCCESS&&!(Registers[0x2388]&1)&&Pauses);
  CHECK(MtkPmicLeaseRelease(&Pmic)==STATUS_SUCCESS&&!Pmic.Lease&&!Broker.AudioLeaseToken);
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_SUCCESS);
  /* An unready WACS status read before Begin takes the journal returns Busy
   * and retries cleanly; a status read failure during Step faults the job,
   * whose Ack clears the response left on WACS2 and closes it. */
  Reset();
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_SUCCESS);
  uint64_t GenerationBeforeReadyRetry=Broker.Generation;
  FailStatusRead=1;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0x0001)==STATUS_SUCCESS&&!Pmic.Uncertain);
  CHECK(Broker.Generation==GenerationBeforeReadyRetry+1U);
  FailStepStatusRead=1;
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0x0000)==STATUS_IO_DEVICE_ERROR&&!Pmic.Uncertain&&
        Broker.State==MtkPmicBrokerStateIdle&&!Channel);
  CHECK(MtkPmicLeaseWrite(&Pmic,0x2388,0x0001,0x0000)==STATUS_SUCCESS&&!(Registers[0x2388]&1));

  /* Firmware without the audio lease. */
  Reset();Legacy=1;
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_NOT_SUPPORTED&&!Pmic.Lease);
  /* A held audio lease (a crashed earlier owner) is Busy. */
  Reset();Broker.AudioLeaseToken=99;
  CHECK(MtkPmicLeaseAcquire(&Pmic,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_DEVICE_BUSY&&!Pmic.Lease);
  CHECK(MtkPmicLeaseAcquire(NULL,MtkPmicLeaseAudioCapture,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK)==STATUS_INVALID_PARAMETER);

  /* A PRM refusal is deferrable only while nothing ran: later it must not
   * look like early boot. */
  Reset();
  MTK_CAPTURE_CODEC *Probe=NULL;
  PrmClosed=TRUE;
  CHECK(MtkCaptureCodecOpen(NULL,&Probe)==STATUS_PRM_INTERFACE_INACCESSIBLE&&!Probe);
  CHECK(!Invocations&&!Pauses&&!Writes&&Allocations==Frees);
  PrmClosed=FALSE;
  RefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  RefuseOperation=MtkPmicBrokerQuery;RefuseInvoke=1;
  CHECK(MtkCaptureCodecOpen(NULL,&Probe)==STATUS_DEVICE_NOT_READY&&!Probe);
  RefuseOperation=MtkPmicBrokerAcquireAudioLease;RefuseInvoke=1;
  CHECK(MtkCaptureCodecOpen(NULL,&Probe)==STATUS_DEVICE_NOT_READY&&!Probe);
  CHECK(!Broker.AudioLeaseToken&&!Writes&&Allocations==Frees);
  Legacy=1;
  CHECK(MtkCaptureCodecOpen(NULL,&Probe)==STATUS_NOT_SUPPORTED&&!Probe);
  Legacy=0;
  CHECK(MtkCaptureCodecOpen(NULL,&Probe)==STATUS_SUCCESS&&Broker.AudioLeaseToken);
  RefuseOperation=MtkPmicBrokerReleaseAudioLease;RefuseInvoke=1;
  CHECK(MtkCaptureCodecClose(Probe)==STATUS_PRM_INTERFACE_INACCESSIBLE&&Probe->Pmic.Lease);
  PrmClosed=TRUE;
  CHECK(MtkCaptureCodecClose(Probe)==STATUS_DEVICE_NOT_READY&&Probe->Pmic.Lease);
  PrmClosed=FALSE;
  CHECK(MtkCaptureCodecClose(Probe)==STATUS_SUCCESS&&Allocations==Frees&&!Broker.AudioLeaseToken);
  /* A missing Ack after an accepted acquire is an I/O error. Nothing stays
   * held; the broker withdraws the unacknowledged grant once its owner is
   * gone, and the next open gets a fresh lease. */
  Reset();RefuseOperation=MtkPmicBrokerAck;RefuseInvoke=1;RefuseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  CHECK(MtkCaptureCodecOpen(NULL,&Probe)==STATUS_IO_DEVICE_ERROR&&!Probe&&Broker.AudioLeaseToken);
  CHECK(MtkCaptureCodecOpen(NULL,&Probe)==STATUS_SUCCESS&&Probe&&Pauses&&Broker.AudioLeaseToken==Probe->Pmic.Lease);
  CHECK(MtkCaptureCodecClose(Probe)==STATUS_SUCCESS&&!Broker.AudioLeaseToken);

  /* The opaque codec handle the capture stream holds for one RUN. */
  Reset();Allocations=Frees=0;
  MTK_CAPTURE_CODEC *Codec=(MTK_CAPTURE_CODEC *)1;
  CHECK(MtkCaptureCodecOpen(NULL,&Codec)==STATUS_SUCCESS&&Codec&&Allocations==1);
  uint32_t Read=0;
  CHECK(MtkCaptureCodecUpdate(Codec,0x2394,1,1)==STATUS_SUCCESS&&Registers[0x2394]==1);
  CHECK(MtkCaptureCodecRead(Codec,0x2394,&Read)==STATUS_SUCCESS&&Read==1);
  CHECK(MtkCaptureCodecUpdate(Codec,0x2394,1,0)==STATUS_SUCCESS);
  CHECK(MtkCaptureCodecUpdate(NULL,0x2394,1,1)==STATUS_INVALID_PARAMETER);
  CHECK(MtkCaptureCodecRead(Codec,0x2394,NULL)==STATUS_INVALID_PARAMETER);
  CHECK(MtkCaptureCodecClose(Codec)==STATUS_SUCCESS&&Frees==1&&!Broker.AudioLeaseToken);
  CHECK(MtkCaptureCodecClose(NULL)==STATUS_SUCCESS);
  /* Fifty RUN/PAUSE leases in a row, each fully released. */
  for(unsigned N=0;N<50;N++){
    CHECK(MtkCaptureCodecOpen(NULL,&Codec)==STATUS_SUCCESS);
    CHECK(MtkCaptureCodecClose(Codec)==STATUS_SUCCESS);
  }
  CHECK(Allocations==51&&Frees==51&&!Broker.AudioLeaseToken);
  /* Refusals free the handle; no allocation means nothing to free. */
  Broker.AudioLeaseToken=99;
  CHECK(MtkCaptureCodecOpen(NULL,&Codec)==STATUS_DEVICE_BUSY&&!Codec&&Frees==52);
  Broker.AudioLeaseToken=0;FailAllocation=1;
  CHECK(MtkCaptureCodecOpen(NULL,&Codec)==STATUS_INSUFFICIENT_RESOURCES&&!Codec&&Allocations==52);
  Irql=DISPATCH_LEVEL;CHECK(MtkCaptureCodecOpen(NULL,&Codec)==STATUS_INVALID_PARAMETER);Irql=PASSIVE_LEVEL;
  CHECK(MtkCaptureCodecOpen(NULL,NULL)==STATUS_INVALID_PARAMETER);
  /* A lost reply holds nothing: close waits for the broker to finish the
   * left write, then releases and frees the handle. */
  CHECK(MtkCaptureCodecOpen(NULL,&Codec)==STATUS_SUCCESS);
  LoseOperation=MtkPmicBrokerBeginAudioWrite;
  CHECK(MtkCaptureCodecUpdate(Codec,0x2388,1,1)==STATUS_IO_DEVICE_ERROR);
  unsigned F=Frees;
  CHECK(MtkCaptureCodecClose(Codec)==STATUS_SUCCESS&&Frees==F+1&&!Broker.AudioLeaseToken&&
        (Registers[0x2388]&1));

  puts("CapturePmicTest passed");
  return 0;
}
