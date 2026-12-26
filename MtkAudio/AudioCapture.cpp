// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioCapture.h"
#include "CaptureMiniport.h"
#include "MicTopology.h"
extern "C" {
#include "CaptureKernel.h"
#include "CaptureUplink.h"
#include "CaptureMemif.h"
#include "AfeCapture.h"
}
#include <string.h>
namespace {
constexpr ULONG Tag=0x48433743; // C7CH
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
class MtkAudioCapture final:public MtkCaptureHost {
public:
 static NTSTATUS Open(MtkAudioCapture **,PIRP,PUNKNOWN,PRESOURCELIST,const MTK_AUDIO_CAPTURE_PLATFORM &);
 void Suspend();
 NTSTATUS Quiesce();
 NTSTATUS Close();
 void Seal();
 void JackConnected(bool Present){if(Topo)Topo->JackConnected(Present);}
 bool Busy() const{return WaveRegistered||TopoRegistered||Connected||Active||Codec||WavePort||TopoPort;}
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID I,void **Out) override{
  if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
  if(memcmp(&I,&Unknown,sizeof I))return STATUS_NOINTERFACE;
  *Out=static_cast<IUnknown *>(this);AddRef();return STATUS_SUCCESS;
 }
 STDMETHODIMP_(ULONG) AddRef() override{return (ULONG)InterlockedIncrement(&Refs);}
 STDMETHODIMP_(ULONG) Release() override{
  LONG N=InterlockedDecrement(&Refs);
  if(!N){auto Parent=Owner;this->~MtkAudioCapture();ExFreePoolWithTag(this,Tag);Parent->Release();}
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
  ULONG Location=0,Value=0;NTSTATUS R=Down(S,&Location,&Value);
  if(R!=STATUS_SUCCESS)Record(MtkCaptureStageStop,R,Location,Value);
  MarkEnd(R==STATUS_SUCCESS);return R;
 }
 void Finished(MtkCaptureStream *S) override{
  // Above PASSIVE_LEVEL the stream stays Active with Released set; the
  // next PASSIVE host call reaps it. At PASSIVE Released is set only once
  // the lock is held: a reap waiting for the same lock (D3, quiesce, a new
  // pin) must not finish and free the stream this call still finishes.
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL){InterlockedExchange(&S->Released,1);return;}
  AddRef();Lock();InterlockedExchange(&S->Released,1);Finish(S);Unlock();Release();
 }
 NTSTATUS Position(MtkCaptureStream *S,ULONG *Out) override;
private:
 friend NTSTATUS MtkAudioCaptureOpen(MtkAudioCapture **,PIRP,PUNKNOWN,PRESOURCELIST,const MTK_AUDIO_CAPTURE_PLATFORM &);
 MtkAudioCapture(const MtkAudioCapture &)=delete;
 MtkAudioCapture &operator=(const MtkAudioCapture &)=delete;
 static void *operator new(size_t,void *P) noexcept{return P;}
 MtkAudioCapture(PUNKNOWN Parent,const MTK_AUDIO_CAPTURE_PLATFORM &Platform):Owner(Parent),P(Platform){
  Parent->AddRef();KeInitializeMutex(&Mutex,0);
  Uplink={this,AfeUpdate,PmicUpdate,PmicRead,Sleep};
 }
 ~MtkAudioCapture()=default;
 void Record(ULONG Stage,NTSTATUS S,ULONG Location,ULONG Value){MtkCaptureRecord(P.Notes,Stage,S,Location,Value);}
 // MtkCaptureAttempt also covers the first capture of each boot, until it
 // stops cleanly, so the next start can name a hang there.
 void MarkBegin(){if(!Proven&&!Marked){MtkCaptureAttemptStage(P.Notes,MtkCaptureStageRun);Marked=true;}}
 void MarkEnd(bool Clean){if(Marked){Marked=false;Proven=Clean;MtkCaptureAttemptEnd(P.Notes);}}
 void Reap(){if(Active&&InterlockedCompareExchange(&Active->Released,0,0))Finish(Active);}
 void Finish(MtkCaptureStream *S);
 NTSTATUS Down(MtkCaptureStream *S,ULONG *Location,ULONG *Value);
 // Locked. A release that failed keeps the lease (CaptureKernel.h); the next
 // RUN, Quiesce or Close repeats it.
 NTSTATUS ReleaseCodec(){return Exact(MtkCaptureCodecReap(&Codec));}
 NTSTATUS Withdraw();
 // MTK_CAPTURE_UPLINK_IO: AFE fields one transaction each under the IRQ
 // lock, codec fields through the PMIC audio lease of this RUN.
 static int32_t AfeUpdate(void *C,uint32_t Offset,uint32_t Mask,uint32_t Value,uint32_t Verify);
 static int32_t PmicUpdate(void *C,uint32_t A,uint32_t M,uint32_t V){
  auto H=static_cast<MtkAudioCapture *>(C);return H->Codec?MtkCaptureCodecUpdate(H->Codec,A,M,V):STATUS_DEVICE_NOT_READY;
 }
 static int32_t PmicRead(void *C,uint32_t A,uint32_t *V){
  auto H=static_cast<MtkAudioCapture *>(C);return H->Codec?MtkCaptureCodecRead(H->Codec,A,V):STATUS_DEVICE_NOT_READY;
 }
 static void Sleep(void *,uint32_t Us){MtkCaptureSleep(nullptr,Us);}
 volatile LONG Refs=1;
 PUNKNOWN Owner;
 MTK_AUDIO_CAPTURE_PLATFORM P;
 MTK_CAPTURE_UPLINK_IO Uplink{};
 KMUTEX Mutex;
 MtkCaptureMiniport *Wave=nullptr;MtkMicTopologyMiniport *Topo=nullptr;
 PPORT WavePort=nullptr,TopoPort=nullptr;
 PUNREGISTERSUBDEVICE WaveUnregister=nullptr,TopoUnregister=nullptr;
 PUNREGISTERPHYSICALCONNECTION Unlink=nullptr;
 bool WaveRegistered=false,TopoRegistered=false,Connected=false;
 MtkCaptureStream *Active=nullptr;
 // The DMA ring between streams. Stock keeps one buffer for the life of each
 // PCM (mtk_afe_pcm_new, mtk-afe-platform-driver.c:243) and reads no status
 // that proves a stopped memif drained: freed only once the AFE is off.
 MTK_WAVECYCLIC_BUFFER Ring={};
 MTK_CAPTURE_CODEC *Codec=nullptr;
 MTK_CAPTURE_INPUT Input=MtkCaptureInputBuiltIn;
 bool Sealed=false;         // no new stream or RUN
 bool Disconnected=false;   // speaker board closed: no ISR, AFE off
 bool Marked=false,Proven=false;
 volatile LONG Gone=0;      // surprise removal: no register access
};

static int32_t UpdateAdc(const MTK_AUDIO_CAPTURE_PLATFORM &P,MTK_CAPTURE_CODEC *Codec,bool AccessAfe,
                         uint32_t Offset,uint32_t Mask,uint32_t Value,uint32_t Verify){
 if(Offset==0x124 && MtkCaptureCodecShared(Codec)){
  /* The v12 common owner holds ADDA_AFE_ON until both paths stop. */
  Mask&=~1u;Verify&=~1u;Value&=Mask;
  if(!Mask&&!Verify)return STATUS_SUCCESS;
 }
 if(!AccessAfe)return STATUS_DEVICE_NOT_READY;
 struct Work {const MTK_AFE_FORMAT_IO *Io;uint32_t Offset,Mask,Value,Verify;};
 Work W={&P.Afe,Offset,Mask,Value,Verify};
 return P.Execute(P.Irq,[](void *X)->NTSTATUS{
  auto Y=static_cast<Work *>(X);uint32_t Old=0;
  int32_t E=Y->Io->Read32(Y->Io->Context,Y->Offset,&Old);if(E)return Transport(E);
  const uint32_t New=(Old&~Y->Mask)|(Y->Value&Y->Mask);
  if(New!=Old){E=Y->Io->Write32(Y->Io->Context,Y->Offset,New);if(E)return Transport(E);}
  if(Y->Verify){
   uint32_t Back=0;E=Y->Io->Read32(Y->Io->Context,Y->Offset,&Back);if(E)return Transport(E);
   if((Back&Y->Verify)!=(Y->Value&Y->Verify))return STATUS_DEVICE_NOT_READY;
  }
  return STATUS_SUCCESS;
 },&W);
}

int32_t MtkAudioCapture::AfeUpdate(void *C,uint32_t Offset,uint32_t Mask,uint32_t Value,uint32_t Verify){
 auto H=static_cast<MtkAudioCapture *>(C);
 return UpdateAdc(H->P,H->Codec,!InterlockedCompareExchange(&H->Gone,0,0)&&!H->Disconnected,
                  Offset,Mask,Value,Verify);
}

static NTSTATUS CheckMicBias(MTK_CAPTURE_CODEC *Codec,uint32_t *Bias){
 // ACCDET owns MICBIAS1's VREF and low-power selection. Confirm the
 // board's 2.6 V reference before enabling the bias supply at bit 0.
 if(!MtkCaptureCodecShared(Codec))return STATUS_NOT_SUPPORTED;
 NTSTATUS R=Exact((NTSTATUS)MtkCaptureCodecRead(Codec,0x239c,Bias));
 return !R&&(*Bias&0x0070)!=0x0060?STATUS_DEVICE_NOT_READY:R;
}

NTSTATUS MtkSpeechMic::Power(const MTK_AUDIO_CAPTURE_PLATFORM &P,bool Enable,bool AccessAfe){
 if(Enable){
  if(Codec||!AccessAfe||!P.CodecPower)return STATUS_INVALID_DEVICE_STATE;
  MTK_CAPTURE_PINS_RESULT Pins={};
  NTSTATUS S=Exact(MtkCapturePinsVerify(&Pins));if(S)return S;
  S=Exact(MtkCaptureCodecOpen(P.CodecPower,&Codec));if(S)return S;
  if(!Codec)return STATUS_DEVICE_NOT_READY;
  if(Input==MtkCaptureInputHeadset){
   uint32_t Bias=0;
   S=CheckMicBias(Codec,&Bias);if(S)return S;
  }
  Powered=true; // the first failing step may still need the full off sequence
 }
 if(!Powered)return Exact(MtkCaptureCodecReap(&Codec));
 struct Context {const MTK_AUDIO_CAPTURE_PLATFORM &P;MTK_CAPTURE_CODEC *Codec;bool Access;};
 Context C={P,Codec,AccessAfe};
 const MTK_CAPTURE_UPLINK_IO Io={&C,
  [](void *V,uint32_t A,uint32_t M,uint32_t D,uint32_t Verify)->int32_t{
   auto X=static_cast<Context *>(V);
   return UpdateAdc(X->P,X->Codec,X->Access,A,M,D,Verify);
  },
  [](void *V,uint32_t A,uint32_t M,uint32_t D)->int32_t{
   return MtkCaptureCodecUpdate(static_cast<Context *>(V)->Codec,A,M,D);
  },
  [](void *V,uint32_t A,uint32_t *D)->int32_t{
   return MtkCaptureCodecRead(static_cast<Context *>(V)->Codec,A,D);
  },MtkCaptureSleep};
 auto R=MtkSpeechUplinkPower(&Io,Input,Enable);
 NTSTATUS S=R.Code==MtkCaptureUplinkOk?STATUS_SUCCESS:Transport(R.Status);
 if(Enable||(S&&AccessAfe))return S;
 // After surprise removal no AFE access is possible. Still drop the PMIC
 // lease following the best-effort analog shutdown, and retain any error.
 Powered=false;
 NTSTATUS Close=Exact(MtkCaptureCodecReap(&Codec));
 return S?S:Close;
}

NTSTATUS MtkAudioCapture::Start(MtkCaptureStream *S){
 if(Sealed||Disconnected||InterlockedCompareExchange(&Gone,0,0)||S!=Active||S->Hardware||S->Pinned)return STATUS_DEVICE_NOT_READY;
 NTSTATUS R=Exact(P.Access(P.AccessContext));if(R!=STATUS_SUCCESS)return R;
 R=ReleaseCodec(); // still owed when the last stop could not release it
 if(R!=STATUS_SUCCESS){Record(MtkCaptureStageCodec,R,MtkCaptureCodecRunClose,0);return R;}
 MTK_CAPTURE_INPUT Selected=MtkCaptureInputBuiltIn;
 if(P.SelectInput){
  R=Exact(P.SelectInput(P.AccessContext,&Selected));
  if(R!=STATUS_SUCCESS)return R;
  if(Selected!=MtkCaptureInputBuiltIn&&Selected!=MtkCaptureInputHeadset)
   return STATUS_DEVICE_DATA_ERROR;
 }
 // The ring PortCls settled on (it may shrink it to whole notifications).
 auto Channel=S->Buffer.Channel;
 const ULONG Ring=Channel->BufferSize();const PHYSICAL_ADDRESS Base=Channel->PhysicalAddress();ULONG Period=0;
 if(!Ring||Ring>S->Buffer.Bytes||Base.QuadPart<=0||(Base.QuadPart&15)||
    (uint64_t)Base.QuadPart+Ring-1>UINT32_MAX||!MtkCaptureStream::Plan(Ring,S->Interval,&Period)){
  Record(MtkCaptureStageMemif,STATUS_DEVICE_DATA_ERROR,Ring,(ULONG)Base.QuadPart);return STATUS_DEVICE_DATA_ERROR;
 }
 S->DmaBase=(uint64_t)Base.QuadPart;S->Ring=Ring;S->Period=Period;
 // VUL12 restarts at the ring start. After a pause PortCls continues from
 // the frozen offset, so the rest of the ring is read once: make it silence.
 const ULONG From=(ULONG)InterlockedCompareExchange(&S->Frozen,0,0);
 if(From&&From<Ring)S->Silence((unsigned char *)S->Buffer.Cpu+From,Ring-From);
 MarkBegin();
 R=MtkCaptureCodecOpen(P.CodecPower,&Codec);
 // Admission may have changed while obtaining the exclusive capture role.
 // Never power a microphone into a speech route awaiting failed-stop cleanup.
 if(R==STATUS_SUCCESS)R=Exact(P.Access(P.AccessContext));
 if(R!=STATUS_SUCCESS){
  (void)ReleaseCodec();
  MarkEnd(false);
  Record(MtkCaptureStageCodec,Exact(R),MtkCaptureCodecRunOpen,0);return Exact(R);
 }
 if(Selected==MtkCaptureInputHeadset){
  uint32_t Bias=0;
  R=CheckMicBias(Codec,&Bias);
  if(R!=STATUS_SUCCESS){
   (void)ReleaseCodec();MarkEnd(false);
   Record(MtkCaptureStageCodec,R,MTK_CAPTURE_UPLINK_PMIC|0x239c,Bias);
   return R;
  }
 }
 Input=Selected;
 S->Hardware=true;
 ULONG Stage=MtkCaptureStageUplink,Location=0,Value=0;
 MTK_CAPTURE_UPLINK_RESULT U=MtkCaptureUplinkPowerUpForInput(&Uplink,Input);
 if(U.Code!=MtkCaptureUplinkOk){R=U.Status<0?(NTSTATUS)U.Status:STATUS_DEVICE_NOT_READY;Location=U.Location;Value=U.Value;}
 if(R==STATUS_SUCCESS){
  Stage=MtkCaptureStageMemif;
  struct Configure {const MTK_AFE_FORMAT_IO *Io;MTK_AFE_CAPTURE_BUFFER Buffer;MTK_AFE_CAPTURE_RESULT Result;};
  Configure W={&P.Afe,{S->DmaBase,Ring,Period},{}};
  R=Exact(P.Execute(P.Irq,[](void *X)->NTSTATUS{
   auto Y=static_cast<Configure *>(X);Y->Result=MtkAfeVul12Configure(&Y->Buffer,Y->Io);
   return Y->Result.Code==MtkAfeCaptureOk?STATUS_SUCCESS:Transport(Y->Result.TransportStatus);
  },&W));
  Location=W.Result.Register;Value=(ULONG)W.Result.Code;
 }
 if(R==STATUS_SUCCESS){R=Exact(MtkWaveCyclicServiceResume(&S->Service));Location=0;Value=0;}
 if(R==STATUS_SUCCESS){
  // Attach the service and enable the memif in one ISR-locked transaction.
  struct Enable {MtkAudioCapture *H;MtkCaptureStream *S;MTK_CAPTURE_MEMIF_RESULT Result;};
  Enable W={this,S,{}};
  R=Exact(P.Execute(P.Irq,[](void *X)->NTSTATUS{
   auto Y=static_cast<Enable *>(X);auto I=Y->H->P.Interrupt;
   InterlockedExchange(&Y->S->Last,0);
   I->CaptureService=&Y->S->Service;InterlockedExchange(&I->CaptureFaulted,0);
   Y->Result=MtkCaptureMemifEnable(&Y->H->P.Afe);
   return Y->Result.Completed?STATUS_SUCCESS:Transport(Y->Result.Status);
  },&W));
  Location=W.Result.Offset;Value=W.Result.Value;
 }
 if(R==STATUS_SUCCESS){
  MtkCaptureSleep(nullptr,MemifSettleUs);
  struct IrqOn {MtkAudioCapture *H;MtkCaptureStream *S;MTK_CAPTURE_MEMIF_RESULT Result;};
  IrqOn W={this,S,{}};
  R=Exact(P.Execute(P.Irq,[](void *X)->NTSTATUS{
   auto Y=static_cast<IrqOn *>(X);
   Y->Result=MtkCaptureMemifStartIrq(&Y->H->P.Afe,Y->S->Period/MtkCaptureStream::FrameBytes);
   if(!Y->Result.Completed)return Transport(Y->Result.Status);
   InterlockedExchange(&Y->S->Running,1);return STATUS_SUCCESS;
  },&W));
  Location=W.Result.Offset;Value=W.Result.Value;
 }
 if(R==STATUS_SUCCESS)return R;
 // Roll back to the stock off state; the start failure is the record kept.
 ULONG L=0,V=0;
 if(Down(S,&L,&V)!=STATUS_SUCCESS)S->Faulted=true;
 MarkEnd(false);
 Record(Stage,R,Location,Value);return R;
}

// Locked. VUL12/IRQ13 off and detached, service paused, uplink down, lease
// released; every step runs even after a failure. Clears Hardware.
NTSTATUS MtkAudioCapture::Down(MtkCaptureStream *S,ULONG *Location,ULONG *Value){
 NTSTATUS First=STATUS_SUCCESS;
 auto Fail=[&](NTSTATUS R,ULONG L,ULONG V){if(First==STATUS_SUCCESS){First=Exact(R);*Location=L;*Value=V;}};
 struct Off {MtkAudioCapture *H;MtkCaptureStream *S;MTK_CAPTURE_MEMIF_RESULT Result;bool Ran;};
 Off W={this,S,{},false};
 NTSTATUS R=STATUS_DEVICE_NOT_READY;
 if(!InterlockedCompareExchange(&Gone,0,0)&&!Disconnected){
  R=P.Execute(P.Irq,[](void *X)->NTSTATUS{
   auto Y=static_cast<Off *>(X);auto T=Y->S;auto G=Y->H;Y->Ran=true;
   if(InterlockedCompareExchange(&T->Running,0,0)){
    // Final position before the memif stops: PortCls reads up to here.
    MTK_AFE_CAPTURE_BUFFER B={T->DmaBase,T->Ring,T->Period};MTK_AFE_POSITION At={};
    MTK_AFE_CAPTURE_RESULT C=MtkAfeVul12Position(&B,&G->P.Afe,&At);
    InterlockedExchange(&T->Frozen,C.Code==MtkAfeCaptureOk?(LONG)At.ByteOffset:InterlockedCompareExchange(&T->Last,0,0));
    InterlockedExchange(&T->Running,0);
   }
   if(G->P.Interrupt->CaptureService==&T->Service)G->P.Interrupt->CaptureService=nullptr;
   Y->Result=MtkCaptureMemifStop(&G->P.Afe);
   return Y->Result.Completed?STATUS_SUCCESS:Transport(Y->Result.Status);
  },&W);
 }
 if(!W.Ran){
  // No transaction: the ISR may still hold the service and VUL12 may still
  // write the ring until the speaker board disconnects and powers the AFE off.
  InterlockedExchange(&S->Frozen,InterlockedCompareExchange(&S->Last,0,0));
  InterlockedExchange(&S->Running,0);
  if(!Disconnected)S->Pinned=true;
  if(!Disconnected)Fail(R,MTK_CAPTURE_UPLINK_AFE|0x1b08u,MTK_CAPTURE_VUL12_ON);
 }else if(R!=STATUS_SUCCESS){
  S->Pinned=true; // detached, but the memif may still be writing
  Fail(R,MTK_CAPTURE_UPLINK_AFE|W.Result.Offset,W.Result.Value);
 }
 if(S->Service.Port){NTSTATUS Q=MtkWaveCyclicServicePause(&S->Service);if(Q!=STATUS_SUCCESS)Fail(Q,0,0);}
 if(Codec){
  MTK_CAPTURE_UPLINK_RESULT U=MtkCaptureUplinkPowerDownForInput(&Uplink,Input);
  if(U.Code!=MtkCaptureUplinkOk)Fail(U.Status<0?(NTSTATUS)U.Status:STATUS_DEVICE_NOT_READY,U.Location,U.Value);
  NTSTATUS C=ReleaseCodec();
  if(C!=STATUS_SUCCESS)Fail(C,MTK_CAPTURE_UPLINK_PMIC,0);
 }
 S->Hardware=false;return First;
}

NTSTATUS MtkAudioCapture::Position(MtkCaptureStream *S,ULONG *Out){
 if(!S||!Out||InterlockedCompareExchange(&Gone,0,0))return STATUS_DEVICE_NOT_READY;
 struct Observation {MtkAudioCapture *H;MtkCaptureStream *S;ULONG Value;};
 Observation X={this,S,0};
 NTSTATUS R=P.Observe(P.Irq,[](void *C)->NTSTATUS{
  auto Y=static_cast<Observation *>(C);auto T=Y->S;auto G=Y->H;
  if(!InterlockedCompareExchange(&T->Running,0,0)){Y->Value=(ULONG)InterlockedCompareExchange(&T->Frozen,0,0);return STATUS_SUCCESS;}
  // The ISR detached a refused service: notifications stopped.
  if(G->P.Interrupt->CaptureService!=&T->Service)return STATUS_DEVICE_NOT_READY;
  MTK_AFE_CAPTURE_BUFFER B={T->DmaBase,T->Ring,T->Period};MTK_AFE_POSITION At={};
  MTK_AFE_CAPTURE_RESULT Q=MtkAfeVul12Position(&B,&G->P.Afe,&At);
  if(Q.Code!=MtkAfeCaptureOk)return Transport(Q.TransportStatus);
  InterlockedExchange(&T->Last,(LONG)At.ByteOffset);Y->Value=At.ByteOffset;return STATUS_SUCCESS;
 },&X);
 if(R==STATUS_SUCCESS)*Out=X.Value;
 return Exact(R);
}

// Locked. PortCls is done with the stream: stop it if it still runs, release
// its service group, keep its ring for the next stream and reopen admission,
// unless DMA or the ISR may still reference them (kept until the speaker
// board is gone).
void MtkAudioCapture::Finish(MtkCaptureStream *S){
 if(S->Hardware)(void)Stop(S);
 if(S->Pinned&&!Disconnected)return;
 if(Disconnected&&P.Interrupt&&P.Interrupt->CaptureService==&S->Service)P.Interrupt->CaptureService=nullptr;
 S->Pinned=false;
 if(MtkWaveCyclicServiceClose(&S->Service,Confirmed,nullptr)!=STATUS_SUCCESS)return;
 if(S->Buffer.Channel&&!Disconnected){Ring=S->Buffer;S->Buffer={};}
 if(MtkWaveCyclicBufferRelease(&S->Buffer)!=STATUS_SUCCESS)return;
 if(Active==S)Active=nullptr;
 S->Destroy();
}

// Lifecycle thread only, never under Mutex: PcUnregisterSubdevice takes the
// PortCls device mutex, which a KS request holds while its SetState or
// NewStream waits for Mutex (portcls.sys DispatchDeviceIoControl/DispatchCreate).
NTSTATUS MtkAudioCapture::Withdraw(){
 NTSTATUS R=STATUS_SUCCESS;
 if(Connected){R=Exact(Unlink->UnregisterPhysicalConnection(P.Device,TopoPort,1,WavePort,1));if(R)return R;Connected=false;}
 if(WaveRegistered){R=Exact(WaveUnregister->UnregisterSubdevice(P.Device,WavePort));if(R)return R;WaveRegistered=false;}
 if(TopoRegistered){R=Exact(TopoUnregister->UnregisterSubdevice(P.Device,TopoPort));if(R)return R;TopoRegistered=false;}
 return R;
}
void MtkAudioCapture::Suspend(){
 AddRef();Lock();Reap();
 if(Active&&Active->Hardware)(void)Stop(Active);
 Unlock();Release();
}
NTSTATUS MtkAudioCapture::Quiesce(){
 AddRef();Lock();Sealed=true;Reap();
 if(Active&&Active->Hardware)(void)Stop(Active);
 NTSTATUS R=ReleaseCodec();
 Unlock();
 if(R==STATUS_SUCCESS)R=Withdraw();
 Release();return R;
}
void MtkAudioCapture::Seal(){
 AddRef();Lock();
 InterlockedExchange(&Gone,1);Sealed=true;
 if(Active&&Active->Hardware)(void)Stop(Active);
 Unlock();Release();
}
NTSTATUS MtkAudioCapture::Close(){
 AddRef();Lock();
 Sealed=true;Disconnected=true;Reap();
 NTSTATUS R=ReleaseCodec();
 if(R==STATUS_SUCCESS)R=MtkWaveCyclicBufferRelease(&Ring);
 Unlock();
 if(R==STATUS_SUCCESS)R=Withdraw();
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

NTSTATUS MtkAudioCapture::Open(MtkAudioCapture **Out,PIRP Irp,PUNKNOWN Parent,PRESOURCELIST Resources,
 const MTK_AUDIO_CAPTURE_PLATFORM &Platform){
 void *M=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(MtkAudioCapture),Tag);
 if(!M)return STATUS_INSUFFICIENT_RESOURCES;
 auto H=new(M) MtkAudioCapture(Parent,Platform);
 auto D=Platform.Device;ULONG Step=1;
 NTSTATUS R=MtkCaptureMiniport::Create(H,&H->Wave);
 if(R==STATUS_SUCCESS){Step=2;R=MtkMicTopologyMiniport::Create(static_cast<IUnknown *>(H),&H->Topo,Platform.WithJack);}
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
  Step=8;static WCHAR Name[]={'M','t','k','T','o','p','o','l','o','g','y','M','i','c',0};
  R=Exact(PcRegisterSubdevice(D,Name,H->TopoPort));if(!R)H->TopoRegistered=true;
 }
 if(R==STATUS_SUCCESS){
  Step=9;static WCHAR Name[]={'M','t','k','W','a','v','e','I','n',0};
  R=Exact(PcRegisterSubdevice(D,Name,H->WavePort));if(!R)H->WaveRegistered=true;
 }
 if(R==STATUS_SUCCESS){
  // Topology bridge output 1 -> wave bridge input 1.
  Step=10;R=Exact(PcRegisterPhysicalConnection(D,H->TopoPort,1,H->WavePort,1));if(!R)H->Connected=true;
 }
 if(R==STATUS_SUCCESS){*Out=H;return R;}
 MtkCaptureRecord(Platform.Notes,MtkCaptureStagePorts,R,Step,0);
 // Nothing ran yet: no stream, no lease, no hardware.
 if(H->Quiesce()==STATUS_SUCCESS&&H->Close()==STATUS_SUCCESS)return R;
 *Out=H;return R;
}

NTSTATUS MtkAudioCaptureOpen(MtkAudioCapture **Out,PIRP Irp,PUNKNOWN Parent,PRESOURCELIST Resources,
 const MTK_AUDIO_CAPTURE_PLATFORM &P){
 if(!Out||!Irp||!Parent||!Resources||!P.Device||!P.Afe.Read32||!P.Afe.Write32||!P.Irq||
    !P.Execute||!P.Observe||!P.Interrupt||!P.Access||!P.ProbeCleanup||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 *Out=nullptr;
 NTSTATUS R=MtkCaptureCodecReap(P.ProbeCleanup);
 if(R!=STATUS_SUCCESS)return Exact(R);
 // A microphone start or first capture that never returned is recorded only.
 MTK_AUDIO_ATTEMPT Attempt={};MtkCaptureAttemptBegin(P.Notes,&Attempt);
 if(Attempt.Previous)
  MtkCaptureRecord(P.Notes,MtkCaptureStageInterrupted,STATUS_SUCCESS,MTK_AUDIO_ATTEMPT_LOCATION(Attempt),Attempt.Previous);
 MtkCaptureAttemptStage(P.Notes,MtkCaptureStagePins);
 MTK_CAPTURE_PINS_RESULT Pins={};
 R=MtkCapturePinsVerify(&Pins);
 if(R!=STATUS_SUCCESS){
  MtkCaptureRecord(P.Notes,MtkCaptureStagePins,Exact(R),((ULONG)Pins.Code<<24)|(Pins.Pin<<12)|Pins.Offset,Pins.Value);
  MtkCaptureAttemptEnd(P.Notes);return Exact(R);
 }
 // PRM may open only after StartDevice returns. A pre-lock refusal can
 // defer the probe to RUN, which always acquires and validates its own lease.
 MtkCaptureAttemptStage(P.Notes,MtkCaptureStageCodec);
 R=MtkCaptureCodecOpen(nullptr,P.ProbeCleanup);
 const bool Deferred=!*P.ProbeCleanup&&(R==STATUS_PRM_INTERFACE_INACCESSIBLE ||
                              (P.CodecPower&&R==STATUS_DEVICE_BUSY));
 const bool Opened=R==STATUS_SUCCESS;
 if(*P.ProbeCleanup){
  const NTSTATUS Cleanup=MtkCaptureCodecReap(P.ProbeCleanup);
  if(Opened)R=Cleanup;
 }
 if(!Deferred&&R!=STATUS_SUCCESS){
  MtkCaptureRecord(P.Notes,MtkCaptureStageCodec,Exact(R),
    Opened?MtkCaptureCodecProbeClose:MtkCaptureCodecProbeOpen,0);
  MtkCaptureAttemptEnd(P.Notes);return Exact(R);
 }
 MtkCaptureAttemptStage(P.Notes,MtkCaptureStagePorts);
 R=MtkAudioCapture::Open(Out,Irp,Parent,Resources,P);
 if(R==STATUS_SUCCESS)MtkCaptureRecord(P.Notes,MtkCaptureStageReady,STATUS_SUCCESS,
  Deferred?MtkCaptureReadyPrmDeferred:0,MTK_AUDIO_ATTEMPT_FOUND(Attempt));
 MtkCaptureAttemptEnd(P.Notes);
 return R;
}
void MtkAudioCaptureSuspend(MtkAudioCapture *C){if(C&&KeGetCurrentIrql()==PASSIVE_LEVEL)C->Suspend();}
NTSTATUS MtkAudioCaptureQuiesce(MtkAudioCapture *C){
 if(!C||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 return C->Quiesce();
}
NTSTATUS MtkAudioCaptureClose(MtkAudioCapture *C){
 if(!C||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 return C->Close();
}
void MtkAudioCaptureSeal(MtkAudioCapture *C){if(C&&KeGetCurrentIrql()==PASSIVE_LEVEL)C->Seal();}
void MtkAudioCaptureJackConnected(MtkAudioCapture *C,bool Present){if(C)C->JackConnected(Present);}
bool MtkAudioCaptureActive(MtkAudioCapture *C){return C&&C->Busy();}
