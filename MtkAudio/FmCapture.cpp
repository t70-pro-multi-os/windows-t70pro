// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FmCapture.h"
#include "CaptureMiniport.h"
#include "FmTopology.h"
extern "C" {
#include "CaptureKernel.h"
#include "FmRecord.h"
#include "FmPath.h"
}
#include <string.h>
namespace {
constexpr ULONG Tag=0x46433743; // C7CF
const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
const GUID PortWaveCyclic={0xb4c90a2a,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID PortTopology={0xb4c90a32,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID UnregisterId={0x16738177,0xe199,0x41f9,{0x9a,0x87,0xab,0xb2,0xa5,0x43,0x2f,0x21}};
const GUID UnlinkId={0x6c38e231,0x2a0d,0x428d,{0x81,0xf8,0x07,0xcc,0x42,0x8b,0xb9,0xa4}};
NTSTATUS Exact(NTSTATUS S){return S==STATUS_SUCCESS?S:(NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S);}
NTSTATUS Transport(int32_t S){return S<0?(NTSTATUS)S:STATUS_DEVICE_NOT_READY;}
NTSTATUS Confirmed(void *){return STATUS_SUCCESS;}
// Stock mt6789_fe_trigger waits 300 us between the memif enable and IRQ start.
constexpr uint32_t MemifSettleUs=300;
}
// Lock order: PortCls device mutex (KS requests) -> Mutex (Lock/Unlock) ->
// AFE interrupt executor (Execute and Observe, a leaf). The microphone's
// mutex and the speaker runtime's StreamLock and diagnostic locks are never
// held with Mutex, and Withdraw never runs under it. ShadowLock
// (diagnostics, a spin lock) is a leaf below all of them: memory copies only.
// Changed runs under the mutex and takes only spin locks and events.
class MtkFmCapture final:public MtkCaptureHost {
public:
 static NTSTATUS Open(MtkFmCapture **,PIRP,PUNKNOWN,PRESOURCELIST,const MTK_AUDIO_CAPTURE_PLATFORM &,void (*)(void *));
 void Suspend();
 NTSTATUS Quiesce();
 NTSTATUS Close();
 void Seal();
 bool Busy() const{return WaveRegistered||TopoRegistered||Connected||Active||WavePort||TopoPort;}
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID I,void **Out) override{
  if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
  if(memcmp(&I,&Unknown,sizeof I))return STATUS_NOINTERFACE;
  *Out=static_cast<IUnknown *>(this);AddRef();return STATUS_SUCCESS;
 }
 STDMETHODIMP_(ULONG) AddRef() override{return (ULONG)InterlockedIncrement(&Refs);}
 STDMETHODIMP_(ULONG) Release() override{
  LONG N=InterlockedDecrement(&Refs);
  if(!N){auto Parent=Owner;this->~MtkFmCapture();ExFreePoolWithTag(this,Tag);Parent->Release();}
  return (ULONG)N;
 }
 void Lock() override{(void)KeWaitForSingleObject(&Mutex,Executive,KernelMode,FALSE,nullptr);}
 void Unlock() override{(void)KeReleaseMutex(&Mutex,FALSE);}
 NTSTATUS Admit(MtkCaptureStream *S) override{
  Reap();
  if(Sealed||InterlockedCompareExchange(&Gone,0,0))return STATUS_DEVICE_NOT_READY;
  if(Active)return STATUS_DEVICE_BUSY;
  Active=S;S->TakeRing(&Ring);return STATUS_SUCCESS;
 }
 NTSTATUS Start(MtkCaptureStream *S) override;
 NTSTATUS Stop(MtkCaptureStream *S) override{
  // The registers as the stream ran, before the memif stops.
  MTK_RENDER_DIAG_AFE Before;Snapshot(&Before);
  ULONG Location=0,Value=0;NTSTATUS R=Down(S,&Location,&Value);
  KIRQL Q;KeAcquireSpinLock(&ShadowLock,&Q);
  Before.Ms=Ms(KeQueryInterruptTime()-RunTime);ShadowStopped=Before;Shadow.Stops++;
  KeReleaseSpinLock(&ShadowLock,Q);
  if(R!=STATUS_SUCCESS)Record(MtkFmCaptureStageStop,R,Location,Value);
  MarkEnd(R==STATUS_SUCCESS);Note(true);return R;
 }
 void Finished(MtkCaptureStream *S) override{
  // As the microphone: above PASSIVE_LEVEL the next PASSIVE host call reaps.
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL){InterlockedExchange(&S->Released,1);return;}
  AddRef();Lock();InterlockedExchange(&S->Released,1);Finish(S);Unlock();Release();
 }
 NTSTATUS Position(MtkCaptureStream *S,ULONG *Out) override;
private:
 friend NTSTATUS MtkFmCaptureOpen(MtkFmCapture **,PIRP,PUNKNOWN,PRESOURCELIST,const MTK_AUDIO_CAPTURE_PLATFORM &,void (*)(void *));
 MtkFmCapture(const MtkFmCapture &)=delete;
 MtkFmCapture &operator=(const MtkFmCapture &)=delete;
 static void *operator new(size_t,void *P) noexcept{return P;}
 MtkFmCapture(PUNKNOWN Parent,const MTK_AUDIO_CAPTURE_PLATFORM &Platform,void (*Notify)(void *)):
  Owner(Parent),P(Platform),Changed(Notify){
  Parent->AddRef();KeInitializeMutex(&Mutex,0);KeInitializeSpinLock(&ShadowLock);
 }
 ~MtkFmCapture()=default;
 void Record(ULONG Stage,NTSTATUS S,ULONG Location,ULONG Value){
  MtkFmCaptureRecord(P.Notes,Stage,S,Location,Value);
  KIRQL Q;KeAcquireSpinLock(&ShadowLock,&Q);
  Shadow.ErrorStage=Stage;Shadow.ErrorStatus=(uint32_t)S;Shadow.ErrorLocation=Location;Shadow.ErrorValue=Value;
  if(Stage==MtkFmCaptureStageStop)Shadow.StopFailures++;else Shadow.StartFailures++;
  KeReleaseSpinLock(&ShadowLock,Q);
 }
 // Locked: the diagnostic flags from the current state, then the caller's
 // record request.
 void Note(bool Notify){
  ULONG Flags=0;
  if(WaveRegistered&&TopoRegistered&&Connected)Flags|=MTK_RENDER_DIAG_FM_PUBLISHED;
  if(Active&&InterlockedCompareExchange(&Active->Running,0,0))Flags|=MTK_RENDER_DIAG_FM_RUNNING;
  if(Active&&Active->Pinned)Flags|=MTK_RENDER_DIAG_FM_PINNED;
  if(ClockCleared)Flags|=MTK_RENDER_DIAG_FM_CLOCK_CLEARED;
  if(Sealed)Flags|=MTK_RENDER_DIAG_FM_SEALED;
  KIRQL Q;KeAcquireSpinLock(&ShadowLock,&Q);Shadow.Flags=Flags;KeReleaseSpinLock(&ShadowLock,Q);
  if(Notify&&Changed&&!Disconnected)Changed(P.AccessContext);
 }
 // Locked: the FM register list in one transaction (read only).
 void Snapshot(MTK_RENDER_DIAG_AFE *Out){
  MtkRenderDiagReadFm(nullptr,nullptr,Out);
  NTSTATUS R=STATUS_DEVICE_NOT_READY;
  if(!InterlockedCompareExchange(&Gone,0,0)&&!Disconnected)
   R=P.Execute(P.Irq,[](void *X)->NTSTATUS{
    auto Y=static_cast<MtkFmCapture *>(X);MtkRenderDiagReadFm(Y->P.Afe.Context,Y->P.Afe.Read32,&Y->Taken);return STATUS_SUCCESS;
   },this);
  if(R==STATUS_SUCCESS)*Out=Taken;else Out->Status=(uint32_t)R;
 }
 static ULONG Ms(ULONGLONG T){return (ULONG)(T/10000);}
 // MtkFmCaptureAttempt also covers the first FM capture of each boot, until
 // it stops cleanly, so the next start can name a hang there.
 void MarkBegin(){if(!Proven&&!Marked){MtkFmCaptureAttemptStage(P.Notes,MtkFmCaptureStageRun);Marked=true;}}
 void MarkEnd(bool Clean){if(Marked){Marked=false;Proven=Clean;MtkFmCaptureAttemptEnd(P.Notes);}}
 void Reap(){if(Active&&InterlockedCompareExchange(&Active->Released,0,0))Finish(Active);}
 void Finish(MtkCaptureStream *S);
 NTSTATUS Down(MtkCaptureStream *S,ULONG *Location,ULONG *Value);
 NTSTATUS Withdraw();
 // One FM path step as one transaction under the AFE interrupt lock.
 typedef MTK_FM_PATH_RESULT (*PathStep)(MtkFmCapture *,MtkCaptureStream *);
 NTSTATUS Step(PathStep F,MtkCaptureStream *S,ULONG *Location,ULONG *Value);
 static MTK_FM_PATH_RESULT ClockOn(MtkFmCapture *H,MtkCaptureStream *){
  uint32_t Cleared=0;MTK_FM_PATH_RESULT R=MtkFmPathClockOn(&H->P.Afe,&Cleared);
  if(Cleared)H->ClockCleared=true;
  return R;
 }
 static MTK_FM_PATH_RESULT ClockOff(MtkFmCapture *H,MtkCaptureStream *){
  MTK_FM_PATH_RESULT R=MtkFmPathClockOff(&H->P.Afe,H->ClockCleared);
  if(R.Completed)H->ClockCleared=false;
  return R;
 }
 static MTK_FM_PATH_RESULT Configure(MtkFmCapture *H,MtkCaptureStream *S){
  MTK_AFE_CAPTURE_BUFFER B={S->DmaBase,S->Ring,S->Period};return MtkFmPathConfigure(&B,&H->P.Afe);
 }
 static MTK_FM_PATH_RESULT Connsys(MtkFmCapture *H,MtkCaptureStream *){return MtkFmPathConnsys(&H->P.Afe);}
 static MTK_FM_PATH_RESULT RouteOn(MtkFmCapture *H,MtkCaptureStream *){return MtkFmPathRoute(&H->P.Afe,1);}
 static MTK_FM_PATH_RESULT RouteOff(MtkFmCapture *H,MtkCaptureStream *){return MtkFmPathRoute(&H->P.Afe,0);}
 static MTK_FM_PATH_RESULT Enable(MtkFmCapture *H,MtkCaptureStream *S){
  // The service is attached in the same transaction as the memif enable.
  auto I=H->P.Interrupt;InterlockedExchange(&S->Last,0);
  I->FmService=&S->Service;InterlockedExchange(&I->FmFaulted,0);
  return MtkFmPathMemifEnable(&H->P.Afe);
 }
 static MTK_FM_PATH_RESULT IrqOn(MtkFmCapture *H,MtkCaptureStream *S){
  MTK_FM_PATH_RESULT R=MtkFmPathStartIrq(&H->P.Afe,S->Period/MtkCaptureStream::FrameBytes);
  if(R.Completed)InterlockedExchange(&S->Running,1);
  return R;
 }
 static MTK_FM_PATH_RESULT Trigger(MtkFmCapture *H,MtkCaptureStream *){return MtkFmPathTrigger(&H->P.Afe);}
 static MTK_FM_PATH_RESULT ConnsysStop(MtkFmCapture *H,MtkCaptureStream *){return MtkFmPathConnsysStop(&H->P.Afe);}
 volatile LONG Refs=1;
 PUNKNOWN Owner;
 MTK_AUDIO_CAPTURE_PLATFORM P;
 KMUTEX Mutex;
 MtkCaptureMiniport *Wave=nullptr;MtkFmTopologyMiniport *Topo=nullptr;
 PPORT WavePort=nullptr,TopoPort=nullptr;
 PUNREGISTERSUBDEVICE WaveUnregister=nullptr,TopoUnregister=nullptr;
 PUNREGISTERPHYSICALCONNECTION Unlink=nullptr;
 bool WaveRegistered=false,TopoRegistered=false,Connected=false;
 MtkCaptureStream *Active=nullptr;
 MTK_WAVECYCLIC_BUFFER Ring={}; // between streams, as the microphone's
 bool ClockCleared=false;   // this owner cleared the ASRC clock gate
 bool Sealed=false;         // no new stream or RUN
 bool Disconnected=false;   // speaker board closed: no ISR, AFE off
 bool Marked=false,Proven=false;
 volatile LONG Gone=0;      // surprise removal: no register access
 void (*Changed)(void *);
 // Diagnostics (MtkFmCaptureDescribe): written under the mutex, copied out
 // by anyone; both under ShadowLock.
 KSPIN_LOCK ShadowLock;
 MTK_RENDER_DIAG_FM Shadow={};
 MTK_RENDER_DIAG_AFE ShadowRun={},ShadowStopped={};
 ULONGLONG RunTime=0;
 MTK_RENDER_DIAG_AFE Taken={};    // Snapshot's transaction buffer (locked)
 volatile LONG PositionCalls=0,LastPosition=0;
public:
 void Describe(MTK_RENDER_DIAG_FM *Out,MTK_RENDER_DIAG_AFE *Run,MTK_RENDER_DIAG_AFE *Stopped){
  KIRQL Q;KeAcquireSpinLock(&ShadowLock,&Q);
  if(Out){
   *Out=Shadow;
   Out->MsSinceRun=Shadow.Flags&MTK_RENDER_DIAG_FM_RUNNING?Ms(KeQueryInterruptTime()-RunTime):MTK_RENDER_DIAG_NO_TIME;
  }
  if(Run)*Run=ShadowRun;
  if(Stopped)*Stopped=ShadowStopped;
  KeReleaseSpinLock(&ShadowLock,Q);
  if(Out){
   Out->PositionCalls=(uint32_t)InterlockedCompareExchange(&PositionCalls,0,0);
   Out->LastPosition=(uint32_t)InterlockedCompareExchange(&LastPosition,0,0);
  }
 }
};

NTSTATUS MtkFmCapture::Step(PathStep F,MtkCaptureStream *S,ULONG *Location,ULONG *Value){
 struct Work {MtkFmCapture *H;MtkCaptureStream *S;PathStep F;MTK_FM_PATH_RESULT Result;};
 Work W={this,S,F,{}};
 NTSTATUS R=Exact(P.Execute(P.Irq,[](void *X)->NTSTATUS{
  auto Y=static_cast<Work *>(X);Y->Result=Y->F(Y->H,Y->S);
  return Y->Result.Completed?STATUS_SUCCESS:Transport(Y->Result.Status);
 },&W));
 *Location=W.Result.Offset;*Value=W.Result.Value;return R;
}

NTSTATUS MtkFmCapture::Start(MtkCaptureStream *S){
 if(Sealed||Disconnected||InterlockedCompareExchange(&Gone,0,0)||S!=Active||S->Hardware||S->Pinned)return STATUS_DEVICE_NOT_READY;
 NTSTATUS R=Exact(P.Access(P.AccessContext));if(R!=STATUS_SUCCESS)return R;
 // The ring PortCls settled on (it may shrink it to whole notifications).
 auto Channel=S->Buffer.Channel;
 const ULONG Ring=Channel->BufferSize();const PHYSICAL_ADDRESS Base=Channel->PhysicalAddress();ULONG Period=0;
 if(!Ring||Ring>S->Buffer.Bytes||Base.QuadPart<=0||(Base.QuadPart&15)||
    (uint64_t)Base.QuadPart+Ring-1>UINT32_MAX||!MtkCaptureStream::Plan(Ring,S->Interval,&Period)){
  Record(MtkFmCaptureStageMemif,STATUS_DEVICE_DATA_ERROR,Ring,(ULONG)Base.QuadPart);Note(true);return STATUS_DEVICE_DATA_ERROR;
 }
 S->DmaBase=(uint64_t)Base.QuadPart;S->Ring=Ring;S->Period=Period;
 // VUL2 restarts at the ring start. After a pause PortCls continues from
 // the frozen offset, so the rest of the ring is read once: make it silence.
 const ULONG From=(ULONG)InterlockedCompareExchange(&S->Frozen,0,0);
 if(From&&From<Ring)S->Silence((unsigned char *)S->Buffer.Cpu+From,Ring-From);
 MarkBegin();
 S->Hardware=true;
 ULONG Stage=MtkFmCaptureStageClock,Location=0,Value=0;
 R=Step(ClockOn,S,&Location,&Value);
 if(R==STATUS_SUCCESS){Stage=MtkFmCaptureStageMemif;R=Step(Configure,S,&Location,&Value);}
 if(R==STATUS_SUCCESS){Stage=MtkFmCaptureStageConnsys;R=Step(Connsys,S,&Location,&Value);}
 if(R==STATUS_SUCCESS){Stage=MtkFmCaptureStageRoute;R=Step(RouteOn,S,&Location,&Value);}
 if(R==STATUS_SUCCESS){Stage=MtkFmCaptureStageIrq;R=Exact(MtkWaveCyclicServiceResume(&S->Service));Location=0;Value=0;}
 if(R==STATUS_SUCCESS)R=Step(Enable,S,&Location,&Value);
 if(R==STATUS_SUCCESS){MtkCaptureSleep(nullptr,MemifSettleUs);R=Step(IrqOn,S,&Location,&Value);}
 if(R==STATUS_SUCCESS){Stage=MtkFmCaptureStageTrigger;R=Step(Trigger,S,&Location,&Value);}
 if(R==STATUS_SUCCESS){
  MTK_RENDER_DIAG_AFE After;Snapshot(&After);After.Ms=0;
  KIRQL Q;KeAcquireSpinLock(&ShadowLock,&Q);
  RunTime=KeQueryInterruptTime();Shadow.Runs++;Shadow.RingBytes=Ring;Shadow.PeriodBytes=Period;
  ShadowRun=After;ShadowStopped=MTK_RENDER_DIAG_AFE{};
  KeReleaseSpinLock(&ShadowLock,Q);
  Note(true);return R;
 }
 // Roll back to the stock off state; the start failure is the record kept.
 ULONG L=0,V=0;
 if(Down(S,&L,&V)!=STATUS_SUCCESS)S->Faulted=true;
 MarkEnd(false);
 Record(Stage,R,Location,Value);Note(true);return R;
}

// Locked. VUL2/IRQ14 off, unrouted and detached, then CONNSYS I2S and the
// ASRC off, interconnect off and the clock gate restored; every step runs
// even after a failure. Clears Hardware.
NTSTATUS MtkFmCapture::Down(MtkCaptureStream *S,ULONG *Location,ULONG *Value){
 NTSTATUS First=STATUS_SUCCESS;
 auto Fail=[&](NTSTATUS R,ULONG L,ULONG V){if(First==STATUS_SUCCESS){First=Exact(R);*Location=L;*Value=V;}};
 struct Off {MtkFmCapture *H;MtkCaptureStream *S;MTK_FM_PATH_RESULT Result;bool Ran;};
 Off W={this,S,{},false};
 NTSTATUS R=STATUS_DEVICE_NOT_READY;
 if(!InterlockedCompareExchange(&Gone,0,0)&&!Disconnected){
  R=P.Execute(P.Irq,[](void *X)->NTSTATUS{
   auto Y=static_cast<Off *>(X);auto T=Y->S;auto G=Y->H;Y->Ran=true;
   if(InterlockedCompareExchange(&T->Running,0,0)){
    // Final position before the memif stops: PortCls reads up to here.
    MTK_AFE_CAPTURE_BUFFER B={T->DmaBase,T->Ring,T->Period};uint32_t At=0;
    MTK_FM_PATH_RESULT C=MtkFmPathPosition(&B,&G->P.Afe,&At);
    InterlockedExchange(&T->Frozen,C.Completed?(LONG)At:InterlockedCompareExchange(&T->Last,0,0));
    InterlockedExchange(&T->Running,0);
   }
   if(G->P.Interrupt->FmService==&T->Service)G->P.Interrupt->FmService=nullptr;
   Y->Result=MtkFmPathMemifStop(&G->P.Afe);
   return Y->Result.Completed?STATUS_SUCCESS:Transport(Y->Result.Status);
  },&W);
 }
 if(!W.Ran){
  // No transaction: the ISR may still hold the service and VUL2 may still
  // write the ring until the speaker board disconnects and powers the AFE off.
  InterlockedExchange(&S->Frozen,InterlockedCompareExchange(&S->Last,0,0));
  InterlockedExchange(&S->Running,0);
  if(!Disconnected){S->Pinned=true;Fail(R,0x1b08u,MTK_FM_VUL2_ON);}
 }else{
  if(R!=STATUS_SUCCESS){
   S->Pinned=true; // detached, but the memif may still be writing
   Fail(R,W.Result.Offset,W.Result.Value);
  }
  // The back end, the interconnect and the clock gate after the memif.
  const PathStep Rest[]={ConnsysStop,RouteOff,ClockOff};
  for(auto F:Rest){ULONG L=0,V=0;NTSTATUS Q=Step(F,S,&L,&V);if(Q!=STATUS_SUCCESS)Fail(Q,L,V);}
 }
 if(S->Service.Port){NTSTATUS Q=MtkWaveCyclicServicePause(&S->Service);if(Q!=STATUS_SUCCESS)Fail(Q,0,0);}
 S->Hardware=false;return First;
}

NTSTATUS MtkFmCapture::Position(MtkCaptureStream *S,ULONG *Out){
 if(!S||!Out||InterlockedCompareExchange(&Gone,0,0))return STATUS_DEVICE_NOT_READY;
 InterlockedIncrement(&PositionCalls);
 struct Observation {MtkFmCapture *H;MtkCaptureStream *S;ULONG Value;};
 Observation X={this,S,0};
 NTSTATUS R=P.Observe(P.Irq,[](void *C)->NTSTATUS{
  auto Y=static_cast<Observation *>(C);auto T=Y->S;auto G=Y->H;
  if(!InterlockedCompareExchange(&T->Running,0,0)){Y->Value=(ULONG)InterlockedCompareExchange(&T->Frozen,0,0);return STATUS_SUCCESS;}
  // The ISR detached a refused service: notifications stopped.
  if(G->P.Interrupt->FmService!=&T->Service)return STATUS_DEVICE_NOT_READY;
  MTK_AFE_CAPTURE_BUFFER B={T->DmaBase,T->Ring,T->Period};uint32_t At=0;
  MTK_FM_PATH_RESULT Q=MtkFmPathPosition(&B,&G->P.Afe,&At);
  if(!Q.Completed)return Transport(Q.Status);
  InterlockedExchange(&T->Last,(LONG)At);Y->Value=At;return STATUS_SUCCESS;
 },&X);
 if(R==STATUS_SUCCESS){*Out=X.Value;InterlockedExchange(&LastPosition,(LONG)X.Value);}
 return Exact(R);
}

// Locked. PortCls is done with the stream: stop it if it still runs, release
// its service group, keep its ring for the next stream and reopen admission,
// unless DMA or the ISR may still reference them (kept until the speaker
// board is gone).
void MtkFmCapture::Finish(MtkCaptureStream *S){
 if(S->Hardware)(void)Stop(S);
 if(S->Pinned&&!Disconnected)return;
 if(Disconnected&&P.Interrupt&&P.Interrupt->FmService==&S->Service)P.Interrupt->FmService=nullptr;
 S->Pinned=false;
 if(MtkWaveCyclicServiceClose(&S->Service,Confirmed,nullptr)!=STATUS_SUCCESS)return;
 if(S->Buffer.Channel&&!Disconnected){Ring=S->Buffer;S->Buffer={};}
 if(MtkWaveCyclicBufferRelease(&S->Buffer)!=STATUS_SUCCESS)return;
 if(Active==S)Active=nullptr;
 S->Destroy();Note(false);
}

// Lifecycle thread only, never under Mutex (as the microphone's Withdraw).
NTSTATUS MtkFmCapture::Withdraw(){
 NTSTATUS R=STATUS_SUCCESS;
 if(Connected){R=Exact(Unlink->UnregisterPhysicalConnection(P.Device,TopoPort,1,WavePort,1));if(R)return R;Connected=false;}
 if(WaveRegistered){R=Exact(WaveUnregister->UnregisterSubdevice(P.Device,WavePort));if(R)return R;WaveRegistered=false;}
 if(TopoRegistered){R=Exact(TopoUnregister->UnregisterSubdevice(P.Device,TopoPort));if(R)return R;TopoRegistered=false;}
 return R;
}
void MtkFmCapture::Suspend(){
 AddRef();Lock();Reap();
 if(Active&&Active->Hardware)(void)Stop(Active);
 Unlock();Release();
}
NTSTATUS MtkFmCapture::Quiesce(){
 AddRef();Lock();Sealed=true;Reap();
 if(Active&&Active->Hardware)(void)Stop(Active);
 Unlock();
 NTSTATUS R=Withdraw();
 Lock();Note(false);Unlock();
 Release();return R;
}
void MtkFmCapture::Seal(){
 AddRef();Lock();
 InterlockedExchange(&Gone,1);Sealed=true;
 if(Active&&Active->Hardware)(void)Stop(Active);
 Note(false);Unlock();Release();
}
NTSTATUS MtkFmCapture::Close(){
 AddRef();Lock();
 Sealed=true;Disconnected=true;Reap();
 NTSTATUS R=MtkWaveCyclicBufferRelease(&Ring);
 Unlock();
 if(R==STATUS_SUCCESS)R=Withdraw();
 Lock();Note(false);Unlock();
 if(R==STATUS_SUCCESS&&Wave)R=Wave->Close();
 if(R==STATUS_SUCCESS&&Topo)R=Topo->Close();
 if(R==STATUS_SUCCESS){
  IUnknown *Held[]={Unlink,WaveUnregister,TopoUnregister,WavePort,TopoPort,Wave,Topo};
  Unlink=nullptr;WaveUnregister=TopoUnregister=nullptr;WavePort=TopoPort=nullptr;Wave=nullptr;Topo=nullptr;
  for(auto U:Held)if(U)U->Release();
  Release(); // the caller's reference
 }
 Release();return R;
}

NTSTATUS MtkFmCapture::Open(MtkFmCapture **Out,PIRP Irp,PUNKNOWN Parent,PRESOURCELIST Resources,
 const MTK_AUDIO_CAPTURE_PLATFORM &Platform,void (*Changed)(void *)){
 void *M=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(MtkFmCapture),Tag);
 if(!M)return STATUS_INSUFFICIENT_RESOURCES;
 auto H=new(M) MtkFmCapture(Parent,Platform,Changed);
 auto D=Platform.Device;ULONG Step=1;
 NTSTATUS R=MtkCaptureMiniport::Create(H,&H->Wave);
 if(R==STATUS_SUCCESS){Step=2;R=MtkFmTopologyMiniport::Create(static_cast<IUnknown *>(H),&H->Topo);}
 if(R==STATUS_SUCCESS){Step=3;R=Exact(PcNewPort(&H->TopoPort,PortTopology));if(!R&&!H->TopoPort)R=STATUS_DEVICE_DATA_ERROR;}
 if(R==STATUS_SUCCESS){Step=4;R=Exact(H->TopoPort->Init(D,Irp,static_cast<IMiniportTopology *>(H->Topo),Parent,Resources));}
 if(R==STATUS_SUCCESS){Step=5;R=Exact(PcNewPort(&H->WavePort,PortWaveCyclic));if(!R&&!H->WavePort)R=STATUS_DEVICE_DATA_ERROR;}
 if(R==STATUS_SUCCESS){Step=6;R=Exact(H->WavePort->Init(D,Irp,static_cast<IMiniportWaveCyclic *>(H->Wave),Parent,Resources));}
 if(R==STATUS_SUCCESS){
  Step=7;R=Exact(H->TopoPort->QueryInterface(UnregisterId,(void **)&H->TopoUnregister));
  if(!R)R=Exact(H->WavePort->QueryInterface(UnregisterId,(void **)&H->WaveUnregister));
  if(!R)R=Exact(H->TopoPort->QueryInterface(UnlinkId,(void **)&H->Unlink));
  if(!R&&(!H->TopoUnregister||!H->WaveUnregister||!H->Unlink))R=STATUS_DEVICE_DATA_ERROR;
 }
 if(R==STATUS_SUCCESS){
  Step=8;static WCHAR Name[]={'M','t','k','T','o','p','o','l','o','g','y','F','m',0};
  R=Exact(PcRegisterSubdevice(D,Name,H->TopoPort));if(!R)H->TopoRegistered=true;
 }
 if(R==STATUS_SUCCESS){
  Step=9;static WCHAR Name[]={'M','t','k','W','a','v','e','F','m',0};
  R=Exact(PcRegisterSubdevice(D,Name,H->WavePort));if(!R)H->WaveRegistered=true;
 }
 if(R==STATUS_SUCCESS){
  // Topology bridge output 1 -> wave bridge input 1.
  Step=10;R=Exact(PcRegisterPhysicalConnection(D,H->TopoPort,1,H->WavePort,1));if(!R)H->Connected=true;
 }
 if(R==STATUS_SUCCESS){H->Lock();H->Note(false);H->Unlock();*Out=H;return R;}
 MtkFmCaptureRecord(Platform.Notes,MtkFmCaptureStagePorts,R,Step,0);
 // Nothing ran yet: no stream, no hardware.
 if(H->Quiesce()==STATUS_SUCCESS&&H->Close()==STATUS_SUCCESS)return R;
 *Out=H;return R;
}

NTSTATUS MtkFmCaptureOpen(MtkFmCapture **Out,PIRP Irp,PUNKNOWN Parent,PRESOURCELIST Resources,
 const MTK_AUDIO_CAPTURE_PLATFORM &P,void (*Changed)(void *)){
 if(!Out||!Irp||!Parent||!Resources||!P.Device||!P.Afe.Read32||!P.Afe.Write32||!P.Irq||
    !P.Execute||!P.Observe||!P.Interrupt||!P.Access||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 *Out=nullptr;
 // An FM open or first FM capture that never returned is recorded only.
 MTK_AUDIO_ATTEMPT Attempt={};MtkFmCaptureAttemptBegin(P.Notes,&Attempt);
 if(Attempt.Previous)
  MtkFmCaptureRecord(P.Notes,MtkFmCaptureStageInterrupted,STATUS_SUCCESS,MTK_AUDIO_ATTEMPT_LOCATION(Attempt),Attempt.Previous);
 MtkFmCaptureAttemptStage(P.Notes,MtkFmCaptureStagePorts);
 NTSTATUS R=MtkFmCapture::Open(Out,Irp,Parent,Resources,P,Changed);
 if(R==STATUS_SUCCESS)MtkFmCaptureRecord(P.Notes,MtkFmCaptureStageReady,STATUS_SUCCESS,0,MTK_AUDIO_ATTEMPT_FOUND(Attempt));
 MtkFmCaptureAttemptEnd(P.Notes);
 return R;
}
void MtkFmCaptureSuspend(MtkFmCapture *C){if(C&&KeGetCurrentIrql()==PASSIVE_LEVEL)C->Suspend();}
NTSTATUS MtkFmCaptureQuiesce(MtkFmCapture *C){
 if(!C||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 return C->Quiesce();
}
NTSTATUS MtkFmCaptureClose(MtkFmCapture *C){
 if(!C||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 return C->Close();
}
void MtkFmCaptureSeal(MtkFmCapture *C){if(C&&KeGetCurrentIrql()==PASSIVE_LEVEL)C->Seal();}
bool MtkFmCaptureActive(MtkFmCapture *C){return C&&C->Busy();}
void MtkFmCaptureDescribe(MtkFmCapture *C,MTK_RENDER_DIAG_FM *Out,MTK_RENDER_DIAG_AFE *Run,MTK_RENDER_DIAG_AFE *Stopped){
 if(C)C->Describe(Out,Run,Stopped);
}
