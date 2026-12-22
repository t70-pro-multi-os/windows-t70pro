// SPDX-License-Identifier: BSD-2-Clause-Patent
/* FmCapture + CaptureMiniport + FmTopology with the real FM path, service,
 * buffer and ISR code, against a PortCls model and an AFE register model
 * under a modelled interrupt lock. Its diagnostic description (the speaker
 * record's FM section) is checked at every step. */
#include "FmCapture.h"
#include "CaptureMiniport.h"
#include "FmTopology.h"
extern "C" {
#include "CaptureKernel.h"
#include "FmRecord.h"
#include "FmPath.h"
}
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <mutex>
#include <thread>
#include <atomic>
#include <vector>
static std::atomic<unsigned> Checks{0};
#define C(X) do{++Checks;assert(X);}while(0)
// ---- kernel ----
static thread_local unsigned Irql;
unsigned char KeGetCurrentIrql(){return (unsigned char)Irql;}
LONG InterlockedIncrement(volatile LONG *P){return __atomic_add_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedDecrement(volatile LONG *P){return __atomic_sub_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedCompareExchange(volatile LONG *P,LONG N,LONG V){__atomic_compare_exchange_n(P,&V,N,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return V;}
LONG InterlockedExchange(volatile LONG *P,LONG V){return __atomic_exchange_n(P,V,__ATOMIC_SEQ_CST);}
static std::map<ULONG,int> Live;static std::mutex PoolLock;
void *ExAllocatePool2(uint64_t F,size_t N,ULONG Tag){C(F==POOL_FLAG_NON_PAGED&&N);std::lock_guard<std::mutex> L(PoolLock);++Live[Tag];return calloc(1,N);}
void ExFreePoolWithTag(void *P,ULONG Tag){std::lock_guard<std::mutex> L(PoolLock);C(P&&Live[Tag]>0);--Live[Tag];free(P);}
static int LiveObjects(){int N=0;for(auto &E:Live)N+=E.second;return N;}
volatile void *RtlCopyDeviceMemory(volatile void *D,volatile const void *S,size_t N){memcpy((void *)D,(const void *)S,N);return D;}
static std::atomic<uint64_t> Clock{30000000ull};
ULONGLONG KeQueryInterruptTime(){return Clock.load();}
static void Advance(unsigned Ms){Clock+=Ms*10000ull;}
static std::vector<std::mutex *> SpinLocks;
void KeInitializeSpinLock(KSPIN_LOCK *L){auto P=new std::mutex;SpinLocks.push_back(P);*L=(uintptr_t)P;}
void KeAcquireSpinLock(KSPIN_LOCK *L,KIRQL *Q){((std::mutex *)*L)->lock();*Q=(KIRQL)Irql;Irql=2;}
void KeReleaseSpinLock(KSPIN_LOCK *L,KIRQL Q){Irql=Q;((std::mutex *)*L)->unlock();}
static std::recursive_mutex HostMutex;static std::atomic<int> MutexDepth{0};static thread_local int HostHeld;
void KeInitializeMutex(KMUTEX *M,ULONG){M->Host=nullptr;}
NTSTATUS KeWaitForSingleObject(void *,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,void *){C(Irql==0);HostMutex.lock();++MutexDepth;++HostHeld;return 0;}
LONG KeReleaseMutex(KMUTEX *,BOOLEAN){--MutexDepth;--HostHeld;HostMutex.unlock();return 0;}
// The PortCls device mutex: held around every KS request (DispatchCreate,
// DispatchDeviceIoControl), and taken by PcUnregisterSubdevice.
static std::recursive_mutex DeviceMutex;
// ---- AFE model and interrupt lock ----
static std::map<uint32_t,uint32_t> Afe;static uint64_t Cursor;
static std::vector<std::pair<uint32_t,uint32_t>> AfeWrites;
constexpr uint32_t NoFault=UINT32_MAX;
static uint32_t FailAfeWrite=NoFault,AgentStuck;static bool IrqLocked;static std::mutex IrqLock;
static NTSTATUS AfeRead(void *Ctx,ULONG O,ULONG *V){
 C(Ctx==&Afe&&IrqLocked);
 if(O==0x218)*V=(ULONG)(Cursor>>32);else if(O==0x21c)*V=(ULONG)Cursor;else *V=Afe[O];
 return 0;
}
static NTSTATUS AfeWrite(void *Ctx,ULONG O,ULONG V){
 C(Ctx==&Afe&&IrqLocked);AfeWrites.push_back({O,V});
 if(FailAfeWrite==O){FailAfeWrite=NoFault;return STATUS_DEVICE_DATA_ERROR;}
 if(O==0x1b04){if(!AgentStuck)Afe[0x1b00]|=V;}
 else if(O==0x1b08){if(AgentStuck!=2)Afe[0x1b00]&=~V;}
 else if(O==0x3a8)Afe[0x3a4]&=~V;
 else Afe[O]=V;
 return 0;
}
static int IrqToken;static unsigned Executes,Observes;static int RefuseExecute,RefuseObserve;
static NTSTATUS Locked(NTSTATUS (*F)(void *),void *X){
 std::lock_guard<std::mutex> L(IrqLock);IrqLocked=true;NTSTATUS S=F(X);IrqLocked=false;return S;
}
static NTSTATUS Execute(void *I,NTSTATUS (*F)(void *),void *X){
 C(I==&IrqToken&&Irql==0);++Executes;if(RefuseExecute)return STATUS_DEVICE_NOT_READY;return Locked(F,X);
}
static NTSTATUS Observe(void *I,NTSTATUS (*F)(void *),void *X){
 C(I==&IrqToken&&Irql<=2);++Observes;if(RefuseObserve)return STATUS_DEVICE_NOT_READY;return Locked(F,X);
}
static NTSTATUS AccessStatus;static int AccessToken;
static NTSTATUS Access(void *C0){C(C0==&AccessToken);return AccessStatus;}
// Record requests: under the owner's mutex, with the access context.
static std::atomic<unsigned> Changes{0};
static void Changed(void *C0){C(C0==&AccessToken&&MutexDepth>0&&!IrqLocked);++Changes;}
// ---- records, marker, sleep ----
static struct {ULONG Stage;NTSTATUS Status;ULONG Location,Value;unsigned Count;} Last,Interrupted;
static ULONG Marker;static unsigned RunMarks,MarkEnds;static std::vector<uint32_t> Sleeps;
static struct _DEVICE_OBJECT Device;
// The notes: an opaque handle here (AudioAttemptTest.c has the real ones).
static int NotesToken;static MTK_AUDIO_NOTES *const Notes=(MTK_AUDIO_NOTES *)&NotesToken;
extern "C" void MtkFmCaptureRecord(MTK_AUDIO_NOTES *N,ULONG Stage,NTSTATUS S,ULONG L,ULONG V){
 C(N==Notes&&Irql==0);Last={Stage,S,L,V,Last.Count+1};if(Stage==MtkFmCaptureStageInterrupted)Interrupted=Last;
}
// The registry side has its own test (AudioAttemptTest.c).
extern "C" void MtkFmCaptureAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *A){
 C(N==Notes&&A);A->Previous=Marker;A->Result=Marker?MtkAudioAttemptRetried:MtkAudioAttemptClean;A->Retry=Marker?3:0;
}
extern "C" void MtkFmCaptureAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){C(N==Notes);Marker=0x100|Stage;if(Stage==MtkFmCaptureStageRun)++RunMarks;}
extern "C" void MtkFmCaptureAttemptEnd(MTK_AUDIO_NOTES *N){C(N==Notes);Marker=0;++MarkEnds;}
extern "C" void MtkCaptureSleep(void *,uint32_t Us){C(Irql==0&&!IrqLocked);Sleeps.push_back(Us);}
// ---- PortCls model ----
static unsigned Notifies,RenderNotifies;static int LiveChannels,LiveGroups,FreedBuffers;static int BaseGroups;static uint64_t Physical=0x40000000;
// portcls.sys CServiceGroup, as in AudioCaptureTest.cpp: a notified group has
// a DPC that another CPU has dequeued until KeFlushQueuedDpcs returns.
static std::mutex DpcLock;static std::vector<IServiceGroup *> Dequeued;
void KeFlushQueuedDpcs(){C(Irql==0);std::lock_guard<std::mutex> L(DpcLock);Dequeued.clear();}
struct Group final:IServiceGroup {
 volatile LONG Refs=1;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{
  LONG N=InterlockedDecrement(&Refs);
  if(!N){{std::lock_guard<std::mutex> L(DpcLock);for(auto G:Dequeued)C(G!=this);}--LiveGroups;delete this;}
  return (ULONG)N;
 }
};
NTSTATUS PcNewServiceGroup(PSERVICEGROUP *Out,PUNKNOWN O){C(!O);++LiveGroups;*Out=new Group;return 0;}
static bool BoardClosed;
struct Channel final:IDmaChannel {
 volatile LONG Refs=1;unsigned char *Mem=nullptr;ULONG Allocated=0,Size=0;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{LONG N=InterlockedDecrement(&Refs);if(!N){C(!Mem);--LiveChannels;delete this;}return (ULONG)N;}
 NTSTATUS AllocateBuffer(ULONG N,PHYSICAL_ADDRESS *)override{Mem=(unsigned char *)calloc(1,N);Allocated=Size=N;return 0;}
 // A stopped memif gives no proof that its last writes landed: the ring may
 // be freed only once the speaker board is closed (AFE off).
 void FreeBuffer()override{C(BoardClosed);free(Mem);Mem=nullptr;++FreedBuffers;}
 void *SystemAddress()override{return Mem;}
 ULONG AllocatedBufferSize()override{return Allocated;}
 void SetBufferSize(ULONG N)override{Size=N;}
 ULONG BufferSize()override{return Size;}
 PHYSICAL_ADDRESS PhysicalAddress()override{PHYSICAL_ADDRESS P;P.QuadPart=(int64_t)Physical;return P;}
 void CopyTo(void *,void *,ULONG)override{C(false);}
};
struct Unregister final:IUnregisterSubdevice {
 volatile LONG Refs=1;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{LONG N=InterlockedDecrement(&Refs);if(!N)delete this;return (ULONG)N;}
 NTSTATUS UnregisterSubdevice(PDEVICE_OBJECT D,PUNKNOWN P)override;
};
struct Unlink final:IUnregisterPhysicalConnection {
 volatile LONG Refs=1;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{LONG N=InterlockedDecrement(&Refs);if(!N)delete this;return (ULONG)N;}
 NTSTATUS UnregisterPhysicalConnection(PDEVICE_OBJECT,PUNKNOWN,ULONG,PUNKNOWN,ULONG)override;
};
static const GUID UnregisterId={0x16738177,0xe199,0x41f9,{0x9a,0x87,0xab,0xb2,0xa5,0x43,0x2f,0x21}};
static const GUID UnlinkId={0x6c38e231,0x2a0d,0x428d,{0x81,0xf8,0x07,0xcc,0x42,0x8b,0xb9,0xa4}};
static int LivePorts;static unsigned ChannelFailures;
struct WavePort final:IPortWaveCyclic {
 volatile LONG Refs=1;IMiniportWaveCyclic *Mini=nullptr;bool Registered=false;bool Render=false;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{LONG N=InterlockedDecrement(&Refs);if(!N){if(Mini)Mini->Release();--LivePorts;delete this;}return (ULONG)N;}
 NTSTATUS QueryInterface(const GUID &I,void **Out)override{
  if(!memcmp(&I,&UnregisterId,sizeof I)){*Out=static_cast<IUnregisterSubdevice *>(new Unregister);return 0;}
  return STATUS_NOINTERFACE;
 }
 NTSTATUS Init(void *D,void *I,PUNKNOWN M,PUNKNOWN A,PRESOURCELIST R)override{
  C(D==&Device&&I&&M&&A&&R);Mini=static_cast<IMiniportWaveCyclic *>(M);Mini->AddRef();
  NTSTATUS S=Mini->Init(A,R,this);if(S){Mini->Release();Mini=nullptr;}return S;
 }
 NTSTATUS NewMasterDmaChannel(IDmaChannel **Out,PUNKNOWN O,PRESOURCELIST R,ULONG Max,BOOLEAN Dma32,BOOLEAN Dma64,DMA_WIDTH,DMA_SPEED)override{
  C(!O&&!R&&Max==196608&&Dma32&&!Dma64);if(ChannelFailures){--ChannelFailures;return STATUS_INSUFFICIENT_RESOURCES;}
  ++LiveChannels;*Out=new Channel;return 0;
 }
 void Notify(IServiceGroup *G)override{
  C(G);{std::lock_guard<std::mutex> L(DpcLock);Dequeued.push_back(G);}if(Render)++RenderNotifies;else ++Notifies;
 }
};
struct TopoPort final:IPortTopology {
 volatile LONG Refs=1;IMiniportTopology *Mini=nullptr;bool Registered=false;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{LONG N=InterlockedDecrement(&Refs);if(!N){if(Mini)Mini->Release();--LivePorts;delete this;}return (ULONG)N;}
 NTSTATUS QueryInterface(const GUID &I,void **Out)override{
  if(!memcmp(&I,&UnregisterId,sizeof I)){*Out=static_cast<IUnregisterSubdevice *>(new Unregister);return 0;}
  if(!memcmp(&I,&UnlinkId,sizeof I)){*Out=static_cast<IUnregisterPhysicalConnection *>(new Unlink);return 0;}
  return STATUS_NOINTERFACE;
 }
 NTSTATUS Init(void *D,void *I,PUNKNOWN M,PUNKNOWN A,PRESOURCELIST R)override{
  C(D==&Device&&I&&M&&A&&R);Mini=static_cast<IMiniportTopology *>(M);Mini->AddRef();
  NTSTATUS S=Mini->Init(A,R,this);if(S){Mini->Release();Mini=nullptr;}return S;
 }
};
static WavePort *Wave;static TopoPort *Topo;static NTSTATUS FailRegister;static int FailRegisterAt;
static std::vector<std::string> Names;static bool Linked;
NTSTATUS Unregister::UnregisterSubdevice(PDEVICE_OBJECT D,PUNKNOWN P){
 C(!HostHeld);std::lock_guard<std::recursive_mutex> L(DeviceMutex);
 C(D==&Device);
 if(P==static_cast<IPort *>(Wave)){C(Wave->Registered);Wave->Registered=false;}
 else {C(P==static_cast<IPort *>(Topo)&&Topo->Registered);Topo->Registered=false;}
 P->Release();return 0;
}
NTSTATUS Unlink::UnregisterPhysicalConnection(PDEVICE_OBJECT D,PUNKNOWN F,ULONG FP,PUNKNOWN T,ULONG TP){
 C(D==&Device&&F==static_cast<IPort *>(Topo)&&FP==1&&T==static_cast<IPort *>(Wave)&&TP==1&&Linked);Linked=false;return 0;
}
static const GUID WaveCyclicId={0xb4c90a2a,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
static const GUID TopologyId={0xb4c90a32,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
NTSTATUS PcNewPort(PPORT *Out,const GUID &Id){
 ++LivePorts;
 if(!memcmp(&Id,&WaveCyclicId,sizeof Id)){Wave=new WavePort;*Out=Wave;return 0;}
 C(!memcmp(&Id,&TopologyId,sizeof Id));Topo=new TopoPort;*Out=Topo;return 0;
}
NTSTATUS PcRegisterSubdevice(PDEVICE_OBJECT D,WCHAR *N,PUNKNOWN P){
 C(D==&Device);std::string S;while(*N)S.push_back((char)*N++);
 if(FailRegisterAt&&(int)Names.size()+1==FailRegisterAt)return FailRegister;
 Names.push_back(S);P->AddRef();
 if(S=="MtkWaveFm"){C(P==static_cast<IPort *>(Wave));Wave->Registered=true;}
 else {C(S=="MtkTopologyFm"&&P==static_cast<IPort *>(Topo));Topo->Registered=true;}
 return 0;
}
NTSTATUS PcRegisterPhysicalConnection(PDEVICE_OBJECT D,PUNKNOWN F,ULONG FP,PUNKNOWN T,ULONG TP){
 C(D==&Device&&F==static_cast<IPort *>(Topo)&&FP==1&&T==static_cast<IPort *>(Wave)&&TP==1);Linked=true;return 0;
}
struct Parent:IUnknown {volatile LONG Refs=1;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{return (ULONG)InterlockedDecrement(&Refs);}};
struct Resources:IResourceList {ULONG AddRef()override{return 1;}ULONG Release()override{return 1;}};
static Parent Adapter;static Resources List;static struct _IRP Irp;
// ---- fixture ----
static WavePort RenderPort;static MTK_WAVECYCLIC_SERVICE RenderService;
static MTK_AFE_DL1_INTERRUPT Handler;
static MTK_AUDIO_CAPTURE_PLATFORM Platform(){
 return {&Device,Notes,{&Afe,AfeRead,AfeWrite},&IrqToken,Execute,Observe,&Handler,Access,&AccessToken};
}
// Boot state: ASRC clock gated, CONNSYS I2S idle with the ASRC bypassed,
// speaker IRQ0 routed to the AP and running.
static void Boot(){
 Afe.clear();Afe[0x004]=0x00001004u;Afe[0xc78]=0x00000040u;Afe[0x3b4]=1;Afe[0x3a0]=1;Afe[0x1b00]=0x10;
}
static void Reset(){
 Boot();Cursor=0;AfeWrites.clear();FailAfeWrite=NoFault;AgentStuck=0;RefuseExecute=RefuseObserve=0;
 AccessStatus=0;Sleeps.clear();Last={};Marker=0;FailRegister=0;FailRegisterAt=0;Names.clear();ChannelFailures=0;
 BoardClosed=false;
 Handler={&Afe,AfeRead,AfeWrite,&RenderService,true,0,0,0};
}
static const GUID AudioType={0x73647561,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
static const GUID Pcm={1,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
static const GUID WaveSpec={0x05589f81,0xc356,0x11ce,{0xbf,1,0,0xaa,0,0x55,0x59,0x5a}};
static void P16(unsigned char *B,unsigned V){B[0]=(unsigned char)V;B[1]=(unsigned char)(V>>8);}
static void P32(unsigned char *B,unsigned V){P16(B,V);P16(B+2,V>>16);}
struct alignas(8) Format {unsigned char B[104];};
static Format MakeFormat(unsigned Size,unsigned Channels,unsigned Rate,unsigned Bits=16){
 Format F={};auto K=(KSDATAFORMAT *)F.B;K->FormatSize=Size;K->MajorFormat=AudioType;K->SubFormat=Pcm;K->Specifier=WaveSpec;
 unsigned char *W=F.B+64;unsigned Align=Channels*Bits/8;
 P16(W,Size==104?0xfffe:1);P16(W+2,Channels);P32(W+4,Rate);P32(W+8,Rate*Align);P16(W+12,Align);P16(W+14,Bits);
 if(Size==104){P16(W+16,22);P16(W+18,Bits);P32(W+20,3);memcpy(W+24,&Pcm,16);}
 return F;
}
struct Pin {PMINIPORTWAVECYCLICSTREAM S=nullptr;PDMACHANNEL D=nullptr;PSERVICEGROUP G=nullptr;
 MtkCaptureStream *X()const{return static_cast<MtkCaptureStream *>(S);}};
static Format F104=MakeFormat(104,2,48000);
static NTSTATUS OpenPin(Pin &P,Format *F=&F104){
 return Wave->Mini->NewStream(&P.S,nullptr,0,0,TRUE,(PKSDATAFORMAT)F->B,&P.D,&P.G);
}
// Pin close releases the stream; the pin's destructor, possibly after the next
// NewStream, drops the group and the channel (CPortPinWaveCyclic).
static void DestroyPin(Pin &P){P.G->Release();P.D->Release();P={};}
static void ClosePin(Pin &P){auto S=P.S;P.S=nullptr;S->Release();DestroyPin(P);}
static NTSTATUS Run(Pin &P){
 NTSTATUS S=P.S->SetState(KSSTATE_ACQUIRE);if(S)return S;S=P.S->SetState(KSSTATE_PAUSE);if(S)return S;
 return P.S->SetState(KSSTATE_RUN);
}
// The stock off state, with the speaker's IRQ0 and DL1 untouched.
static bool Off(){
 return !(Afe[0x1b00]&0x80000u)&&!(Afe[0x3a0]&0x4000u)&&!(Afe[0x3b4]&0x4000u)&&!(Afe[0xc78]&1u)&&(Afe[0xc78]&0x40u)&&
  !(Afe[0xc80]&1u)&&!(Afe[0xc94]&1u)&&!(Afe[0x980]&4u)&&!(Afe[0x984]&8u)&&(Afe[0x004]&0x1000u)&&
  !Handler.FmService&&(Afe[0x1b00]&0x10u)&&(Afe[0x3a0]&1u)&&(Afe[0x3b4]&1u);
}
static bool Running(){
 return (Afe[0x1b00]&0x80000u)&&(Afe[0x3a0]&0x4000u)&&(Afe[0x3b4]&0x4000u)&&!(Afe[0x3d4]&0x4000u)&&
  Afe[0xc78]==0x00000A0Du&&(Afe[0xc80]&0x11u)==0x11u&&Afe[0xc94]==0x00FF5987u&&Afe[0xc8c]==0x001E0000u&&
  Afe[0xc90]==0x00140000u&&(Afe[0x980]&4u)&&(Afe[0x984]&8u)&&!(Afe[0x004]&0x1000u)&&Handler.FmService;
}
static MtkFmCapture *OpenFm(){
 MtkFmCapture *M=nullptr;C(MtkFmCaptureOpen(&M,&Irp,&Adapter,&List,Platform(),Changed)==0&&M);
 C(Wave&&Topo&&Wave->Registered&&Topo->Registered&&Linked&&Wave->Mini&&Topo->Mini);return M;
}
static void CloseFm(MtkFmCapture *M){
 C(MtkFmCaptureQuiesce(M)==0&&!Wave->Registered&&!Topo->Registered&&!Linked);
 BoardClosed=true;C(MtkFmCaptureClose(M)==0&&!LiveChannels);BoardClosed=false;
}
static size_t IndexOf(uint32_t Offset,uint32_t Value,size_t From=0){
 for(size_t I=From;I<AfeWrites.size();I++)if(AfeWrites[I].first==Offset&&AfeWrites[I].second==Value)return I;
 return SIZE_MAX;
}
static BOOLEAN Isr(){std::lock_guard<std::mutex> L(IrqLock);IrqLocked=true;BOOLEAN B=MtkAfeDl1Interrupt(nullptr,&Handler);IrqLocked=false;return B;}
struct Described {MTK_RENDER_DIAG_FM F;MTK_RENDER_DIAG_AFE Run,Stopped;};
// Memory only, at any IRQL up to DISPATCH_LEVEL, without the owner's mutex.
static Described Describe(MtkFmCapture *M){
 Described D;memset(&D,0xee,sizeof D);const unsigned Before=Irql;Irql=2;auto E=Executes;
 MtkFmCaptureDescribe(M,&D.F,&D.Run,&D.Stopped);C(Executes==E&&Irql==2);Irql=Before;
 MTK_RENDER_DIAG_FM Only;MtkFmCaptureDescribe(M,&Only,nullptr,nullptr);C(Only.Flags==D.F.Flags&&Only.Runs==D.F.Runs);
 return D;
}
static bool Taken(const MTK_RENDER_DIAG_AFE &A){return A.Status==0&&A.Valid==0xffffffffu;}
static bool Empty(const MTK_RENDER_DIAG_AFE &A){MTK_RENDER_DIAG_AFE Z={};return !memcmp(&A,&Z,sizeof Z);}
constexpr ULONG Published=MTK_RENDER_DIAG_FM_PUBLISHED,FmRunning=MTK_RENDER_DIAG_FM_RUNNING,
 Cleared=MTK_RENDER_DIAG_FM_CLOCK_CLEARED;

int main(){
 RenderPort.Render=true;C(MtkWaveCyclicServiceAcquire(&RenderService,&RenderPort)==0);
 BaseGroups=LiveGroups;
 Reset();
 const LONG AdapterRefs=Adapter.Refs;const int ObjectsBefore=LiveObjects();

 // ---- open: marker, registration; no hardware ----
 auto M=OpenFm();
 C(Last.Stage==MtkFmCaptureStageReady&&Last.Status==0&&!Marker&&MarkEnds==1&&AfeWrites.empty());
 C((Names==std::vector<std::string>{"MtkTopologyFm","MtkWaveFm"}));
 C(Adapter.Refs>AdapterRefs&&MtkFmCaptureActive(M));
 {
  auto D=Describe(M);
  C(D.F.Flags==Published&&!D.F.Runs&&!D.F.Stops&&!D.F.StartFailures&&!D.F.StopFailures&&!D.F.ErrorStage);
  C(D.F.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&!D.F.OpenStatus&&!D.F.Irq14&&Empty(D.Run)&&Empty(D.Stopped)&&!Changes);
  MtkFmCaptureDescribe(nullptr,&D.F,nullptr,nullptr);
 }

 // ---- descriptors: FM_RX bridge pin, its name, a stereo internal jack ----
 PPCFILTER_DESCRIPTOR D=nullptr;C(Wave->Mini->GetDescription(&D)==0&&D->PinCount==2&&D->NodeCount==1);
 C(Topo->Mini->GetDescription(&D)==0&&D->PinCount==2&&D->ConnectionCount==1);
 {
  const GUID FmRx={0x834a733c,0xf485,0x41c0,{0xa6,0x2b,0x51,0x30,0x25,0x01,0x4e,0x40}};
  const GUID FmName={0x046238f9,0x955c,0x4fec,{0xaa,0xd6,0x4e,0x64,0x75,0xa4,0x9b,0xa7}};
  auto &In=D->Pins[0].KsPinDescriptor;
  C(!memcmp(In.Category,&FmRx,sizeof FmRx)&&In.Name&&!memcmp(In.Name,&FmName,sizeof FmName)&&In.DataFlow==KSPIN_DATAFLOW_IN);
  C(D->Pins[1].KsPinDescriptor.DataFlow==KSPIN_DATAFLOW_OUT&&!D->Pins[1].AutomationTable&&!D->Pins[1].KsPinDescriptor.Name);
  auto Link=(const PCCONNECTION_DESCRIPTOR *)D->Connections;
  C(Link->FromNode==PCFILTER_NODE&&Link->FromNodePin==0&&Link->ToNode==PCFILTER_NODE&&Link->ToNodePin==1);
  auto T=(const PCAUTOMATION_TABLE *)D->Pins[0].AutomationTable;C(T&&T->PropertyCount==1);
  ULONG Instance[2]={0,0};unsigned char Value[64];
  PCPROPERTY_REQUEST R={Topo->Mini,nullptr,PCFILTER_NODE,&T->Properties[0],1,8,Instance,0,Value,nullptr};
  C(T->Properties[0].Handler(&R)==STATUS_BUFFER_OVERFLOW&&R.ValueSize==36);
  R.ValueSize=64;C(T->Properties[0].Handler(&R)==0&&R.ValueSize==36);
  ULONG J[9];memcpy(J,Value,36);
  C(J[0]==36&&J[1]==1&&J[2]==3&&J[3]==0&&J[4]==0&&J[5]==14&&J[6]==1&&J[7]==1&&J[8]==1);
  Instance[0]=1;R.ValueSize=64;C(T->Properties[0].Handler(&R)==STATUS_INVALID_PARAMETER);
 }

 // ---- format admission: 48 kHz stereo S16 only ----
 {
  Pin P;Format Mono=MakeFormat(104,1,48000),R32=MakeFormat(104,2,32000);
  C(OpenPin(P,&Mono)==STATUS_NOT_SUPPORTED&&OpenPin(P,&R32)==STATUS_NOT_SUPPORTED&&!LiveChannels);
  C(OpenPin(P)==0);ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups); // the ring stays for the next stream
 }

 // ---- one stream: the stock order, IRQ14, position, pause/resume, stop ----
 {
  Pin P;C(OpenPin(P)==0&&LiveChannels==1&&LiveGroups==BaseGroups+1);
  ULONG Size=0;C(P.S->SetNotificationFreq(10,&Size)==10&&Size==1920);
  AfeWrites.clear();Sleeps.clear();auto Requests=Changes.load();
  C(Run(P)==0&&Running()&&RunMarks==1&&Marker==(0x100u|MtkFmCaptureStageRun));
  auto S=P.X();C(Handler.FmService==&S->Service&&!Handler.CaptureService&&S->Ring==192000&&S->Period==1920);
  // Described: running, the gate it cleared, the ring, and the registers
  // just after the trigger (read only: no write after the start sequence).
  {
   auto Writes=AfeWrites.size();auto D=Describe(M);C(AfeWrites.size()==Writes&&Changes==Requests+1);
   C(D.F.Flags==(Published|FmRunning|Cleared)&&D.F.Runs==1&&D.F.MsSinceRun==0&&D.F.RingBytes==192000&&D.F.PeriodBytes==1920);
   C(Taken(D.Run)&&D.Run.Ms==0&&D.Run.Value[18]==0xA0Du&&!(D.Run.Value[1]&0x1000u)&&D.Run.Value[3]==(10u<<24));
   C(D.Run.Value[31]==0x80010u&&D.Run.Value[16]==4u&&D.Run.Value[17]==8u&&D.Run.Value[11]==0x4001u&&Empty(D.Stopped));
   for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++)
    C(I==6||I==7||D.Run.Value[I]==Afe[MtkRenderDiagFmOffsets[I]]);
   Advance(2500);C(Describe(M).F.MsSinceRun==2500);
  }
  C(Afe[0x214]==Physical&&Afe[0x224]==Physical+192000-1&&!Afe[0x210]&&!Afe[0x220]);
  C(Afe[0x20c]==(10u<<24)&&(Afe[0x60c]&0x3ffff)==480&&((Afe[0x2e8]>>24)&0xf)==10);
  C(Afe[0x1b00]==0x80010u&&Afe[0x3a0]==0x4001u&&Afe[0x3b4]==0x4001u); // the speaker's bits kept
  size_t Clock=IndexOf(0x004,0x4),Base=IndexOf(0x214,(uint32_t)Physical),Fmt=IndexOf(0xc78,0xc),
   Route=IndexOf(0x980,4),Enable=IndexOf(0x1b04,0x80000u),Count=IndexOf(0x60c,480),
   On=IndexOf(0x3a0,0x4001u),I2s=IndexOf(0xc78,0xA0Du),Asm=IndexOf(0xc80,0x11u);
  C(Clock<Base&&Base<Fmt&&Fmt<Route&&Route<Enable&&Enable<Count&&Count<On&&On<I2s&&I2s<Asm&&Asm!=SIZE_MAX);
  bool Settled=false;for(auto U:Sleeps)Settled|=U==300;C(Settled);
  // IRQ14 reaches this stream's service through the real ISR.
  Afe[0x3a4]=0x4000;auto Before=Notifies;
  C(Isr()&&Notifies==Before+1&&!Afe[0x3a4]&&!Handler.Faulted&&!RenderNotifies&&Handler.Fm==1);
  // Position from VUL2_CUR at DISPATCH_LEVEL.
  Cursor=Physical+1920*3;ULONG Pos=0;Irql=2;C(P.S->GetPosition(&Pos)==0&&Pos==5760);Irql=0;
  C(Describe(M).F.PositionCalls==1&&Describe(M).F.LastPosition==5760);
  // Pause: final position frozen, path off, clock gate restored, ISR detached.
  Requests=Changes;
  Cursor=Physical+4000;C(P.S->SetState(KSSTATE_PAUSE)==0&&Off()&&!Marker&&MarkEnds>=2);
  // Described: stopped, the registers just before the memif stopped.
  {
   auto D=Describe(M);C(Changes==Requests+1);
   C(D.F.Flags==Published&&D.F.Stops==1&&!D.F.StopFailures&&D.F.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&D.F.Runs==1);
   C(Taken(D.Stopped)&&D.Stopped.Ms==2500&&D.Stopped.Value[7]==(uint32_t)(Physical+4000)&&D.Stopped.Value[18]==0xA0Du);
   C((D.Stopped.Value[31]&0x80000u)&&(D.Stopped.Value[11]&0x4000u)&&Taken(D.Run)&&D.Run.Ms==0);
  }
  Cursor=Physical+9000;C(P.S->GetPosition(&Pos)==0&&Pos==4000);
  // A spurious IRQ14 while stopped is not routed: never claimed or cleared.
  Afe[0x3a4]=0x4000;auto Unclaimed=Handler.Unclaimed;
  C(!Isr()&&Handler.Unclaimed==Unclaimed+1&&Afe[0x3a4]==0x4000&&Notifies==Before+1);Afe[0x3a4]=0;
  // Resume: the ring after the frozen offset reads as silence once.
  memset(S->Buffer.Cpu,0xaa,192000);
  C(P.S->SetState(KSSTATE_RUN)==0&&Running()&&RunMarks==1);
  {auto D=Describe(M);C(D.F.Runs==2&&D.F.Flags==(Published|FmRunning|Cleared)&&Empty(D.Stopped)&&D.F.MsSinceRun==0);}
  auto Cpu=(const unsigned char *)S->Buffer.Cpu;C(Cpu[3999]==0xaa&&Cpu[4000]==0&&Cpu[191999]==0);
  Cursor=Physical+64;C(P.S->GetPosition(&Pos)==0&&Pos==64);
  C(P.S->SetState(KSSTATE_PAUSE)==0&&P.S->SetState(KSSTATE_STOP)==0&&P.S->GetPosition(&Pos)==0&&Pos==0&&Off());
  ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups&&!FreedBuffers);
 }

 // ---- a clock gate already open is used as found and left open ----
 {
  Afe[0x004]=0x4;Pin P;C(OpenPin(P)==0);AfeWrites.clear();
  C(Run(P)==0&&Afe[0x004]==0x4&&IndexOf(0x004,0x4)==SIZE_MAX);
  C(Describe(M).F.Flags==(Published|FmRunning)); // not this owner's to restore
  C(P.S->SetState(KSSTATE_STOP)==0&&Afe[0x004]==0x4&&IndexOf(0x004,0x1004)==SIZE_MAX);
  ClosePin(P);Afe[0x004]=0x1004;
 }

 // ---- 50 open -> run -> stop -> close cycles on the one ring ----
 {
  for(unsigned N=0;N<50;N++){
   Pin P;C(OpenPin(P)==0&&P.D->BufferSize()==192000);ULONG Size=0;C(P.S->SetNotificationFreq(10,&Size)==10);
   auto Cpu=(unsigned char *)P.D->SystemAddress();C(!Cpu[0]&&!Cpu[191999]); // not the previous recording
   C(Run(P)==0&&Running());memset(Cpu,0x5a,192000);
   Cursor=Physical+16*(N+1);ULONG Pos=0;C(P.S->GetPosition(&Pos)==0&&Pos==16*(N+1));
   Afe[0x3a4]=0x4000;C(Isr()&&!Afe[0x3a4]);
   C(P.S->SetState(KSSTATE_PAUSE)==0&&P.S->SetState(KSSTATE_STOP)==0&&Off());
   P.D->SetBufferSize(96000);
   ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups);
  }
  C(!FreedBuffers);
 }

 // ---- close during RUN: stopped, released, reopened ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  ClosePin(P);C(Off()&&LiveChannels==1&&LiveGroups==BaseGroups);
  Pin Q;C(OpenPin(Q)==0&&Run(Q)==0&&Running());ClosePin(Q);C(Off());
 }

 // ---- reopened before the old pin's destructor ran ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  Afe[0x3a4]=0x4000;C(Isr());
  auto S=P.S;P.S=nullptr;S->Release();C(Off());
  Pin Q;C(OpenPin(Q)==0&&Q.D==P.D&&Q.G!=P.G&&LiveChannels==1&&Run(Q)==0&&Running());
  DestroyPin(P);C(Running()&&LiveChannels==1&&LiveGroups==BaseGroups+1&&Q.D->SystemAddress());
  ClosePin(Q);C(Off());
 }

 // ---- one stream at a time; races admit one ----
 {
  Pin P,Q;C(OpenPin(P)==0&&OpenPin(Q)==STATUS_DEVICE_BUSY&&!Q.S&&LiveChannels==1);
  C(Run(P)==0);C(OpenPin(Q)==STATUS_DEVICE_BUSY);ClosePin(P);
  for(unsigned N=0;N<20;N++){
   Pin A,B;NTSTATUS SA=0,SB=0;
   std::thread T1([&]{SA=OpenPin(A);}),T2([&]{SB=OpenPin(B);});T1.join();T2.join();
   C((SA==0)!=(SB==0)&&(SA==STATUS_DEVICE_BUSY||SB==STATUS_DEVICE_BUSY)&&LiveChannels==1);
   ClosePin(SA==0?A:B);
  }
  C(LiveChannels==1&&LiveGroups==BaseGroups);
 }

 // ---- adapter D3 while running; RUN again after D0 ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  auto Requests=Changes.load();
  Cursor=Physical+2048;MtkFmCaptureSuspend(M);C(Off()&&Changes==Requests+1&&Describe(M).F.Flags==Published);
  ULONG Pos=0;C(P.S->GetPosition(&Pos)==0&&Pos==2048);
  AccessStatus=STATUS_DEVICE_NOT_READY;auto E=Executes;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY&&Executes==E&&Off());
  AccessStatus=0;C(P.S->SetState(KSSTATE_RUN)==0&&Running());
  C(P.S->SetState(KSSTATE_PAUSE)==0&&Off());ClosePin(P);
 }

 // ---- a refused FM notification stops only IRQ14 ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  auto S=P.X();C(MtkWaveCyclicServicePause(&S->Service)==0);
  // Paused service: accepted, not submitted.
  Afe[0x3a4]=0x4000;auto N=Notifies;C(Isr()&&Notifies==N&&Handler.FmService==&S->Service);
  C(MtkWaveCyclicServiceResume(&S->Service)==0);
  // Model a service that refuses: detach through a closed copy.
  MTK_WAVECYCLIC_SERVICE Closed={};WavePort Other;C(MtkWaveCyclicServiceAcquire(&Closed,&Other)==0);
  C(MtkWaveCyclicServiceClose(&Closed,[](void *)->NTSTATUS{return 0;},nullptr)==0);
  Handler.FmService=&Closed;Afe[0x3a4]=0x4001;auto R=RenderNotifies;
  C(Isr()&&!Handler.Faulted&&Handler.FmFaulted&&!Handler.FmService&&RenderNotifies==R+1);
  C(Describe(M).F.Flags==(Published|FmRunning|Cleared)); // the refusal is the ISR's to report
  C(!(Afe[0x3a0]&0x4000u)&&(Afe[0x3a0]&1u)&&!Afe[0x3a4]);
  // Notifications stopped: the position reports it, the stop still runs.
  ULONG Pos=0;C(P.S->GetPosition(&Pos)==STATUS_DEVICE_NOT_READY);
  C(P.S->SetState(KSSTATE_PAUSE)==0&&Off());ClosePin(P);
  Handler.FmFaulted=0;
  // The next run re-attaches and clears the latch.
  Pin Q;C(OpenPin(Q)==0&&Run(Q)==0&&Running()&&!Handler.FmFaulted);ClosePin(Q);C(Off());
 }

 // ---- start failures roll back to the stock off state, per stage ----
 {
  Pin P;C(OpenPin(P)==0);
  struct {uint32_t Offset;ULONG Stage;} Faults[]={
   {0x004,MtkFmCaptureStageClock},{0x214,MtkFmCaptureStageMemif},{0x20c,MtkFmCaptureStageMemif},
   {0xc78,MtkFmCaptureStageConnsys},{0xc94,MtkFmCaptureStageConnsys},{0x980,MtkFmCaptureStageRoute},
   {0x3b4,MtkFmCaptureStageIrq},{0x1b04,MtkFmCaptureStageIrq},{0x60c,MtkFmCaptureStageIrq},
   {0x3a0,MtkFmCaptureStageIrq},{0xc80,MtkFmCaptureStageTrigger}};
  auto Failures=Describe(M).F.StartFailures;auto Runs=Describe(M).F.Runs;
  for(auto F:Faults){
   Afe[0x60c]=0; // the IRQ14 count is only written when it changes
   FailAfeWrite=F.Offset;auto Requests=Changes.load();
   C(P.S->SetState(KSSTATE_RUN)!=0&&Last.Stage==F.Stage&&Last.Location==F.Offset&&Off()&&!Marker);
   C(FailAfeWrite==NoFault&&!P.X()->Faulted&&!P.X()->Hardware);
   auto D=Describe(M);
   C(D.F.StartFailures==++Failures&&D.F.Runs==Runs&&D.F.ErrorStage==F.Stage&&D.F.ErrorLocation==F.Offset);
   C(D.F.ErrorStatus==(uint32_t)STATUS_DEVICE_DATA_ERROR&&D.F.Flags==Published&&Changes==Requests+1);
  }
  AgentStuck=1; // VUL2_ON never reads back
  C(P.S->SetState(KSSTATE_RUN)!=0&&Last.Stage==MtkFmCaptureStageIrq&&Last.Location==0x1b00&&Off());
  AgentStuck=0;
  // Platform not accessible: nothing is touched.
  AccessStatus=STATUS_DEVICE_NOT_READY;auto E=Executes;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY&&Executes==E);AccessStatus=0;
  // Unsupported ring geometry from the channel.
  static_cast<Channel *>(P.D)->Size=1000;E=Executes;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_DATA_ERROR&&Last.Stage==MtkFmCaptureStageMemif&&Executes==E);
  {auto D=Describe(M);C(D.F.ErrorStage==MtkFmCaptureStageMemif&&D.F.ErrorLocation==1000&&D.F.ErrorValue==(uint32_t)Physical);}
  static_cast<Channel *>(P.D)->Size=96000;ULONG Size=0;
  C(P.S->SetNotificationFreq(20,&Size)==20&&Size==3840&&Run(P)==0&&P.X()->Ring==96000&&(Afe[0x60c]&0x3ffff)==960);
  C(P.S->SetState(KSSTATE_STOP)==0&&Off());
  ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups);
 }

 // ---- a stop failure after the memif keeps the stream usable ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  FailAfeWrite=0xc80; // ASM_ON off
  auto Before=Describe(M).F;
  C(P.S->SetState(KSSTATE_PAUSE)!=0&&Last.Stage==MtkFmCaptureStageStop&&Last.Location==0xc80);
  {
   auto D=Describe(M);
   C(D.F.StopFailures==Before.StopFailures+1&&D.F.Stops==Before.Stops+1&&D.F.StartFailures==Before.StartFailures);
   C(D.F.ErrorStage==MtkFmCaptureStageStop&&D.F.ErrorLocation==0xc80&&D.F.Flags==Published&&Taken(D.Stopped));
  }
  // The memif stopped and the later steps still ran: interconnect off, gate restored.
  C(!(Afe[0x1b00]&0x80000u)&&!Handler.FmService&&!(Afe[0x980]&4u)&&(Afe[0x004]&0x1000u)&&!P.X()->Pinned&&P.X()->Faulted);
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY); // faulted until closed
  ClosePin(P);C(LiveChannels==1);
  Afe[0xc80]&=~1u;Pin Q;C(OpenPin(Q)==0&&Run(Q)==0&&Running());ClosePin(Q);C(Off());
 }

 // ---- an IRQ lock that refuses the stop pins the stream until the board is gone ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  RefuseExecute=1;
  C(P.S->SetState(KSSTATE_PAUSE)!=0&&Last.Stage==MtkFmCaptureStageStop&&Last.Location==0x1b08&&P.X()->Pinned&&P.X()->Faulted);
  {
   auto D=Describe(M);
   C(D.F.Flags==(Published|MTK_RENDER_DIAG_FM_PINNED|Cleared)&&D.F.ErrorLocation==0x1b08);
   C(D.Stopped.Status==(uint32_t)STATUS_DEVICE_NOT_READY&&!D.Stopped.Valid); // the read was refused too
  }
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY);
  ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups+1); // DMA may still write the ring
  Pin Q;C(OpenPin(Q)==STATUS_DEVICE_BUSY);
  RefuseExecute=0;
  C(MtkFmCaptureQuiesce(M)==0&&!FreedBuffers);
  {auto D=Describe(M);C(D.F.Flags==(MTK_RENDER_DIAG_FM_SEALED|MTK_RENDER_DIAG_FM_PINNED|Cleared));}
  auto Requests=Changes.load();BoardClosed=true;
  C(MtkFmCaptureClose(M)==0&&Changes==Requests); // no request once the board is gone
  C(!LiveChannels&&LiveGroups==BaseGroups&&!Handler.FmService&&!LivePorts&&LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs);
 }

 // ---- release above PASSIVE_LEVEL is reaped by the next open ----
 Reset();M=OpenFm();
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&P.S->SetState(KSSTATE_PAUSE)==0);
  auto S=P.S;P.S=nullptr;Irql=2;S->Release();Irql=0;P.D->Release();P.G->Release();
  C(LiveChannels==1);
  Pin Q;C(OpenPin(Q)==0&&LiveChannels==1&&Run(Q)==0);ClosePin(Q);C(LiveChannels==1);
 }
 CloseFm(M);
 // ---- KS requests race the withdrawal: neither waits for the other ----
 for(unsigned N=0;N<20;N++){
  Reset();M=OpenFm();Pin P;C(OpenPin(P)==0);
  std::atomic<bool> Stop{false},Started{false};
  std::thread Requests([&]{
   while(!Stop){
    std::lock_guard<std::recursive_mutex> L(DeviceMutex);
    (void)P.S->SetState(KSSTATE_RUN);(void)P.S->SetState(KSSTATE_PAUSE);Started=true;
   }
  });
  while(!Started)std::this_thread::yield();
  C(MtkFmCaptureQuiesce(M)==0&&!Wave->Registered&&!Topo->Registered);
  Stop=true;Requests.join();C(Off());
  ClosePin(P);BoardClosed=true;C(MtkFmCaptureClose(M)==0&&!LiveChannels);
 }
 Reset();M=OpenFm();
 // ---- Quiesce during RUN: stopped, withdrawn, no new streams; Close frees ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  C(MtkFmCaptureQuiesce(M)==0&&Off()&&!Wave->Registered&&!Topo->Registered&&!Linked);
  C(Describe(M).F.Flags==MTK_RENDER_DIAG_FM_SEALED&&Taken(Describe(M).Stopped));
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY);
  auto Mini=Wave->Mini;Mini->AddRef();Pin Q;
  C(Mini->NewStream(&Q.S,nullptr,0,0,TRUE,(PKSDATAFORMAT)F104.B,&Q.D,&Q.G)==STATUS_DEVICE_NOT_READY);
  BoardClosed=true;C(MtkFmCaptureClose(M)==0&&LiveChannels==1); // the open pin's ring
  ULONG Pos=1;C(P.S->GetPosition(&Pos)==0);
  ClosePin(P);Mini->Release();
  C(!LiveChannels&&LiveGroups==BaseGroups&&!LivePorts&&LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs);
 }

 // ---- surprise removal: no register access ----
 Reset();M=OpenFm();
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  auto E=Executes;MtkFmCaptureSeal(M);
  C(Executes==E&&P.X()->Pinned);
  {
   auto D=Describe(M);
   C(D.F.Flags==(Published|MTK_RENDER_DIAG_FM_SEALED|MTK_RENDER_DIAG_FM_PINNED|Cleared)&&D.Stopped.Status==(uint32_t)STATUS_DEVICE_NOT_READY);
  }
  ULONG Pos=0;C(P.S->GetPosition(&Pos)==0);
  ClosePin(P);C(LiveChannels==1&&MtkFmCaptureQuiesce(M)==0);
  BoardClosed=true;C(MtkFmCaptureClose(M)==0&&!LiveChannels&&!LivePorts&&!Handler.FmService);
  C(LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs);
 }

 // ---- open refusals: nothing is published ----
 Reset();
 {
  MtkFmCapture *N=nullptr;
  for(int At=1;At<=2;At++){
   FailRegisterAt=At;FailRegister=STATUS_INSUFFICIENT_RESOURCES;Names.clear();
   C(MtkFmCaptureOpen(&N,&Irp,&Adapter,&List,Platform())==STATUS_INSUFFICIENT_RESOURCES&&!N);
   C(Last.Stage==MtkFmCaptureStagePorts&&Last.Location==(ULONG)(7+At)&&!Marker&&!LivePorts&&!Linked);
  }
  FailRegisterAt=0;
  C(MtkFmCaptureOpen(nullptr,&Irp,&Adapter,&List,Platform())==STATUS_INVALID_PARAMETER);
  C(LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs&&AfeWrites.empty());
 }
 // ---- a marker, however often this build was interrupted: recorded, the
 // open goes on and the Ready record names the marker ----
 Marker=0x139;
 {
  auto Count=Last.Count;Names.clear();M=OpenFm();
  C(Interrupted.Status==0&&Interrupted.Value==0x139&&Interrupted.Location==((ULONG(MtkAudioAttemptRetried)<<8)|3));
  C(Last.Count==Count+2&&Last.Stage==MtkFmCaptureStageReady&&Last.Status==0&&Last.Value==(0x139u<<16)&&!Marker);
  CloseFm(M);
 }
 // ---- a stream left by a failed channel allocation reopens admission ----
 M=OpenFm();
 {
  ChannelFailures=1;Pin P;C(OpenPin(P)==STATUS_INSUFFICIENT_RESOURCES&&!P.S&&!LiveChannels);
  C(OpenPin(P)==0);ClosePin(P);
  ChannelFailures=1;C(OpenPin(P)==0&&ChannelFailures==1);ClosePin(P); // no new contiguous memory needed
 }
 CloseFm(M);
 C(!LiveChannels&&LiveGroups==BaseGroups&&!LivePorts&&LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs&&!MutexDepth);
 C(MtkWaveCyclicServiceClose(&RenderService,[](void *)->NTSTATUS{return 0;},nullptr)==0);
 C(!LiveGroups);
 for(auto L:SpinLocks)delete L;
 printf("FmCaptureTest passed (%u checks)\n",Checks.load());
 return 0;
}
