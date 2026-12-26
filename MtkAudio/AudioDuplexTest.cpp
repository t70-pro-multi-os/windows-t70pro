// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Speaker, microphone and FM receiver on one adapter: the real runtime of
 * AudioCyclicStart.cpp (StreamLock, reclaim worker, render diagnostics,
 * adapter power) with the real microphone owner (AudioCapture, MicTopology,
 * uplink and VUL12 code), the real FM owner (FmCapture, FmTopology, FM path),
 * their miniport, service and buffer code and the real AFE ISR. The board
 * edge and the render stream are AudioDriverTest's fakes; AFE and PMIC
 * registers and PortCls are models. Render, microphone and FM pins are
 * opened, run and closed from separate threads in every order and
 * concurrently, under an IRQ13/IRQ14 storm with spurious IRQ14 and empty
 * interrupts, with adapter D3/D0, a refused IRQ14 notification, a faulted
 * ISR, a stalled PMIC lease, a parked render reclaim and device release with
 * capture pins still open. Every KMUTEX and spin lock, the IRQ executor
 * (which the ISR shares), every PMIC call and PortCls's device mutex are
 * observed: the three owners never nest their locks, none is held while a
 * filter is withdrawn, spin locks are leaves and the lock graph has no cycle.
 * PortCls keeps the rest of its contract too: a service DPC that was dequeued
 * runs until KeFlushQueuedDpcs, a pin drops its channel and group after the
 * next pin opened, and a capture ring is freed only with the AFE off. */
#define MTK_AUDIO_DUPLEX_TEST 1
#define MTK_AUDIO_FM_REAL 1
#include "AudioDriverTest.cpp"
#include "CaptureMiniport.h"
#include "MicTopology.h"
#include "FmTopology.h"
#include "AfeDl1Interrupt.h"
extern "C" {
#include "CaptureKernel.h"
#include "CaptureUplink.h"
#include "FmRecord.h"
}
#include <algorithm>
#include <array>
#include <functional>
#include <future>
#include <map>
#include <set>
#include <string>

namespace duplex {
// AudioCyclicStart, AudioCapture, FmCapture, AudioExportOwner (the exported
// render stream and its state mutex)
constexpr ULONG RuntimeTag=0x53433741,CaptureTag=0x48433743,FmTag=0x46433743,ExportTag=0x58413754;
constexpr ULONG ExecClass=1,PmicClass=2,SpinClass=3,DeviceClass=4;
constexpr auto Patience=std::chrono::seconds(30);
// ---- live pool allocations, to attribute each KMUTEX to its owner ----
std::mutex PoolLock;std::map<uintptr_t,std::pair<size_t,ULONG>> Pool;
void OnPool(void *P,size_t Bytes,ULONG Tag){
 std::lock_guard<std::mutex> L(PoolLock);
 if(Bytes)Pool[(uintptr_t)P]={Bytes,Tag};else Pool.erase((uintptr_t)P);
}
ULONG OwnerOf(const void *A){
 std::lock_guard<std::mutex> L(PoolLock);auto X=(uintptr_t)A;
 auto I=Pool.upper_bound(X);if(I==Pool.begin())return 0;--I;
 return X<I->first+I->second.first?I->second.second:0;
}
unsigned LiveWithTag(ULONG Tag){
 std::lock_guard<std::mutex> L(PoolLock);unsigned N=0;
 for(auto &E:Pool)if(E.second.second==Tag)N++;
 return N;
}
// ---- lock observer: edges "held -> acquired" per thread ----
// KMUTEXes are attributed to their owner, spin locks form their own class.
typedef std::pair<const void *,ULONG> Node;
int ExecToken,PmicToken,DeviceToken,ExportToken;
std::mutex GraphLock;std::set<std::pair<Node,Node>> Edges;bool FmShadowUnderRuntime;
thread_local std::vector<std::pair<const void *,Node>> Held; // the lock, its node
void Track(const void *L,bool Acquire,bool Spin=false){
 if(!Acquire){
  for(size_t I=Held.size();I--;)if(Held[I].first==L){Held.erase(Held.begin()+(long)I);return;}
  C(false);
 }
 const ULONG Class=L==&ExecToken?ExecClass:L==&PmicToken?PmicClass:L==&DeviceToken?DeviceClass:0;
 const ULONG Owner=Class?0:OwnerOf(L);
 // One node for the state mutex of every exported stream: each lives for one pin.
 const Node N={!Spin&&Owner==ExportTag?&ExportToken:L,Spin?SpinClass:Class?Class:Owner};
 {
  std::lock_guard<std::mutex> G(GraphLock);
  for(auto &H:Held)if(H.first!=L){
   Edges.insert({H.second,N});
   // The FM owner's diagnostic spin lock taken under the runtime's locks.
   if(Spin&&Owner==FmTag&&H.second.second==RuntimeTag)FmShadowUnderRuntime=true;
  }
 }
 Held.push_back({L,N});
}
// portcls.sys holds its device mutex while it creates a pin, handles a KS
// request (SetState), starts the device and changes its power state, and
// PcUnregisterSubdevice takes it. Observed only, never really held: one
// owner's stall must still show up in another owner's call.
struct DeviceMutex {
 DeviceMutex(){Track(&DeviceToken,true);}
 ~DeviceMutex(){Track(&DeviceToken,false);}
};
// ---- IRQ executor: one mutex for the ISR-locked transactions and the ISR ----
thread_local bool InExec;
std::mutex ExecLock;
NTSTATUS Locked(NTSTATUS (*F)(void *),void *A){
 C(!InExec);std::lock_guard<std::mutex> L(ExecLock);Track(&ExecToken,true);InExec=true;
 NTSTATUS S=F(A);InExec=false;Track(&ExecToken,false);return S;
}
// ---- PMIC codec model behind the lease ----
std::atomic<bool> CodecOpen{false},StallPmic{false},PmicStalled{false};
std::atomic<unsigned> CodecOpens{0},CodecCloses{0};
std::mutex StallLock;std::condition_variable StallCv;
uint16_t Pmic[0x8000],PmicBase[0x8000];char CodecToken;
bool WiredFixture=false;
MTK_AUDIO_CODEC_POWER *SharedCapturePower=nullptr;
void PmicReset(){
 memset(Pmic,0,sizeof Pmic);
 Pmic[0x2422]=0x0010;Pmic[0x220C]=0x0006;Pmic[0x2292]=0x00AD;Pmic[0x22CC]=0x3000;Pmic[0x1AC4]=1;Pmic[0x0030]=0x0FF0;
 Pmic[0x23A0]=0x0A0A;memcpy(PmicBase,Pmic,sizeof Pmic);
}
// Every lease call: PASSIVE, never inside the IRQ executor.
struct PmicCall {
 PmicCall(){C(Irql==PASSIVE_LEVEL&&!InExec);Track(&PmicToken,true);}
 ~PmicCall(){Track(&PmicToken,false);}
};
// ---- capture records and markers ----
std::mutex RecordLock;unsigned CaptureRecords;
std::atomic<ULONG> CaptureMarker{0};std::atomic<unsigned> CaptureRunMarks{0};
std::atomic<ULONG> FmMarker{0};std::atomic<unsigned> FmRunMarks{0},FmRecords{0};
// ---- PortCls model for the microphone and FM filters ----
std::atomic<int> LiveChannels{0},LiveGroups{0},LivePorts{0};
// Notifications submitted per wave filter: 1 microphone, 2 FM.
std::atomic<unsigned> Notifies[3];
// Notify queues the group's DPC. Another CPU has already dequeued it: it uses
// the group until it returns, which only KeFlushQueuedDpcs waits for.
std::mutex DpcLock;std::set<IServiceGroup *> Dequeued;
struct Group final:IServiceGroup {
 volatile LONG Refs=1;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{
  LONG N=InterlockedDecrement(&Refs);
  if(!N){{std::lock_guard<std::mutex> L(DpcLock);C(!Dequeued.count(this));}--LiveGroups;delete this;}
  return (ULONG)N;
 }
};
// The board teardown count when the adapter started: another one since then
// means that the AFE is off.
unsigned BoardUp;
struct Channel final:IDmaChannel {
 volatile LONG Refs=1;unsigned char *Mem=nullptr;ULONG Allocated=0,Size=0;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{LONG N=InterlockedDecrement(&Refs);if(!N){C(!Mem);--LiveChannels;delete this;}return (ULONG)N;}
 NTSTATUS AllocateBuffer(ULONG N,PHYSICAL_ADDRESS *)override{Mem=(unsigned char *)calloc(1,N);Allocated=Size=N;return 0;}
 void FreeBuffer()override{C(!Mem||Closes!=BoardUp);free(Mem);Mem=nullptr;}
 void *SystemAddress()override{return Mem;}
 ULONG AllocatedBufferSize()override{return Allocated;}
 void SetBufferSize(ULONG N)override{Size=N;}
 ULONG BufferSize()override{return Size;}
 PHYSICAL_ADDRESS PhysicalAddress()override{PHYSICAL_ADDRESS P;P.QuadPart=0x40000000;return P;}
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
const GUID UnregisterId={0x16738177,0xe199,0x41f9,{0x9a,0x87,0xab,0xb2,0xa5,0x43,0x2f,0x21}};
const GUID UnlinkId={0x6c38e231,0x2a0d,0x428d,{0x81,0xf8,0x07,0xcc,0x42,0x8b,0xb9,0xa4}};
const GUID WaveCyclicId={0xb4c90a2a,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID TopologyId={0xb4c90a32,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
struct WavePort final:IPortWaveCyclic {
 volatile LONG Refs=1;IMiniportWaveCyclic *Mini=nullptr;bool Registered=false;unsigned Kind=0;
 ULONG AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 ULONG Release()override{LONG N=InterlockedDecrement(&Refs);if(!N){if(Mini)Mini->Release();--LivePorts;delete this;}return (ULONG)N;}
 NTSTATUS QueryInterface(const GUID &I,void **Out)override{
  if(!memcmp(&I,&UnregisterId,sizeof I)){*Out=static_cast<IUnregisterSubdevice *>(new Unregister);return 0;}
  return STATUS_NOINTERFACE;
 }
 NTSTATUS Init(void *D,void *I,PUNKNOWN M,PUNKNOWN A,PRESOURCELIST R)override{
  C(D==ExpectedDevice&&I&&M&&A&&R);Mini=static_cast<IMiniportWaveCyclic *>(M);Mini->AddRef();
  NTSTATUS S=Mini->Init(A,R,this);if(S){Mini->Release();Mini=nullptr;}return S;
 }
 NTSTATUS NewMasterDmaChannel(IDmaChannel **Out,PUNKNOWN O,PRESOURCELIST R,ULONG,BOOLEAN Dma32,BOOLEAN Dma64,DMA_WIDTH,DMA_SPEED)override{
  C(!O&&!R&&Dma32&&!Dma64);++LiveChannels;*Out=new Channel;return 0;
 }
 void Notify(IServiceGroup *G)override{
  C(G&&Kind<3);Notifies[Kind]++;std::lock_guard<std::mutex> L(DpcLock);Dequeued.insert(G);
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
  C(D==ExpectedDevice&&I&&M&&A&&R);Mini=static_cast<IMiniportTopology *>(M);Mini->AddRef();
  NTSTATUS S=Mini->Init(A,R,this);if(S){Mini->Release();Mini=nullptr;}return S;
 }
};
// One topology/wave pair per endpoint, told apart by the subdevice names.
struct Endpoint {WavePort *Wave=nullptr;TopoPort *Topo=nullptr;bool Linked=false;};
// AudioDriverTest mocks the render Wave and Topology registrations.
ULONG RenderObjects;
ULONG CaptureObjects;
Endpoint MicEp,FmEp;WavePort *NewWave;TopoPort *NewTopo;
Endpoint &ByTopology(PUNKNOWN P){return P==static_cast<IPort *>(MicEp.Topo)?MicEp:FmEp;}
NTSTATUS Unregister::UnregisterSubdevice(PDEVICE_OBJECT D,PUNKNOWN P){
 DeviceMutex Device;
 C(D==ExpectedDevice && CaptureObjects);--CaptureObjects;
 WavePort *W=P==static_cast<IPort *>(MicEp.Wave)?MicEp.Wave:P==static_cast<IPort *>(FmEp.Wave)?FmEp.Wave:nullptr;
 if(W){C(W->Registered);W->Registered=false;}
 else {auto &E=ByTopology(P);C(P==static_cast<IPort *>(E.Topo)&&E.Topo->Registered);E.Topo->Registered=false;}
 P->Release();return 0;
}
NTSTATUS Unlink::UnregisterPhysicalConnection(PDEVICE_OBJECT D,PUNKNOWN F,ULONG FP,PUNKNOWN T,ULONG TP){
 auto &E=ByTopology(F);
 C(D==ExpectedDevice&&F==static_cast<IPort *>(E.Topo)&&FP==1&&T==static_cast<IPort *>(E.Wave)&&TP==1&&E.Linked);
 E.Linked=false;return 0;
}
// ---- pin formats ----
struct alignas(8) Format {unsigned char B[104];};
void P16(unsigned char *B,unsigned V){B[0]=(unsigned char)V;B[1]=(unsigned char)(V>>8);}
void P32(unsigned char *B,unsigned V){P16(B,V);P16(B+2,V>>16);}
Format Stereo48k(){
 static const GUID AudioType={0x73647561,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
 static const GUID Pcm={1,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
 static const GUID WaveSpec={0x05589f81,0xc356,0x11ce,{0xbf,1,0,0xaa,0,0x55,0x59,0x5a}};
 Format F={};auto K=(KSDATAFORMAT *)F.B;K->FormatSize=104;K->MajorFormat=AudioType;K->SubFormat=Pcm;K->Specifier=WaveSpec;
 unsigned char *W=F.B+64;
 P16(W,0xfffe);P16(W+2,2);P32(W+4,48000);P32(W+8,48000*4);P16(W+12,4);P16(W+14,16);
 P16(W+16,22);P16(W+18,16);P32(W+20,3);memcpy(W+24,&Pcm,16);
 return F;
}
Format F104=Stereo48k();
// ---- adapter under test ----
MTK_WAVECYCLIC_BOARD *Board;MTK_WAVECYCLIC_FACTORY *Factory;MTK_WAVECYCLIC_MINIPORT_PROVIDER Provider;
IMiniportWaveCyclic *Mic,*Tuner; // held references to the microphone and FM filters' miniports
IAdapterPowerManagement *Power;
std::atomic<unsigned> DlRestores{0};
std::atomic<bool> FailIsrClear{false}; // the ISR's next status clear fails once
} // namespace duplex

// The runtime's executor and observer, the AFE writes both captures make,
// and the render stream's DL1 restore after D0, all on the models above.
NTSTATUS MtkAfeIrqRecoveryExecute(void *R,NTSTATUS (*F)(void *),void *A){
 C(R==&LastBoard->Irq&&F&&A&&Irql==PASSIVE_LEVEL);return duplex::Locked(F,A);
}
NTSTATUS MtkAfeIrqRecoveryObserve(void *R,NTSTATUS (*F)(void *),void *A){
 C(R==&LastBoard->Irq&&F&&A&&Irql<=DISPATCH_LEVEL);return duplex::Locked(F,A);
}
// Surprise removal publishes the ISR's removal (from then on it touches no
// register and returns FALSE) and disconnects the line. Record the owned
// IRQ enables and the routed pending status at that moment, then stop: the
// caller is a child process that never pretends to release the adapter.
namespace duplex {unsigned Removals;ULONG RemovedOn=~0u,RemovedPending=~0u;}
NTSTATUS MtkAfeIrqRecoverySurpriseRemove(MTK_AFE_IRQ_RECOVERY *R,NTSTATUS (*)(void *),void *){
 C(R==&LastBoard->Irq&&Irql==PASSIVE_LEVEL&&!duplex::InExec);
 std::lock_guard<std::mutex> L(duplex::ExecLock);
 duplex::Removals++;duplex::RemovedOn=AfeRegs[0x3a0/4]&0x6001u;
 duplex::RemovedPending=AfeRegs[0x3b4/4]&AfeRegs[0x3a4/4]&0x87ffffffu;
 return STATUS_DEVICE_NOT_READY;
}
extern "C" int32_t MtkAfeMappedWrite32(void *,uint32_t A,uint32_t V){
 C(duplex::InExec&&A<sizeof AfeRegs&&!(A&3));
 if(A==0x1b04)AfeRegs[0x1b00/4]|=V;            // memif agent enable/disable set/clear
 else if(A==0x1b08)AfeRegs[0x1b00/4]&=~V;
 else if(A==0x3a8)AfeRegs[0x3a4/4]&=~V;        // IRQ status clear
 else AfeRegs[A/4]=V;
 return 0;
}
NTSTATUS MtkWaveCyclicStream::RestoreDl1(){C((void *)this==(void *)RelPlaceholder);duplex::DlRestores++;return STATUS_SUCCESS;}
extern "C" NTSTATUS MtkCaptureCodecOpen(MTK_AUDIO_CODEC_POWER *Power,MTK_CAPTURE_CODEC **Out){
 if(Power&&duplex::WiredFixture){
  C(!duplex::SharedCapturePower);
  NTSTATUS S=MockCodecTake(Power,1u<<MtkCodecCapture);
  if(S!=STATUS_SUCCESS)return S;
  duplex::SharedCapturePower=Power;
 }
 duplex::PmicCall P;C(Out&&!duplex::CodecOpen);duplex::CodecOpen=true;duplex::CodecOpens++;
 *Out=(MTK_CAPTURE_CODEC *)&duplex::CodecToken;return 0;
}
extern "C" NTSTATUS MtkCaptureCodecClose(MTK_CAPTURE_CODEC *H){
 if(duplex::SharedCapturePower){
  NTSTATUS S=MockCodecDrop(duplex::SharedCapturePower,1u<<MtkCodecCapture);
  if(S!=STATUS_SUCCESS)return S;
  duplex::SharedCapturePower=nullptr;
 }
 duplex::PmicCall P;C(H==(MTK_CAPTURE_CODEC *)&duplex::CodecToken&&duplex::CodecOpen);
 duplex::CodecOpen=false;duplex::CodecCloses++;return 0;
}
extern "C" BOOLEAN MtkCaptureCodecShared(const MTK_CAPTURE_CODEC *){return duplex::SharedCapturePower!=nullptr;}
extern "C" int32_t MtkCaptureCodecUpdate(void *H,uint32_t A,uint32_t M,uint32_t V){
 duplex::PmicCall P;C(H==&duplex::CodecToken&&duplex::CodecOpen&&A<0x8000);
 if(duplex::StallPmic){
  // A slow lease: the capture start keeps its mutex and the lease here.
  std::unique_lock<std::mutex> L(duplex::StallLock);duplex::PmicStalled=true;duplex::StallCv.notify_all();
  duplex::StallCv.wait(L,[]{return !duplex::StallPmic;});duplex::PmicStalled=false;
 }
 duplex::Pmic[A]=(uint16_t)((duplex::Pmic[A]&~M)|(V&M));return 0;
}
extern "C" int32_t MtkCaptureCodecRead(void *H,uint32_t A,uint32_t *V){
 duplex::PmicCall P;C(H==&duplex::CodecToken&&duplex::CodecOpen&&A<0x8000&&V);*V=duplex::Pmic[A];return 0;
}
extern "C" void MtkCaptureRecord(MTK_AUDIO_NOTES *N,ULONG,NTSTATUS,ULONG,ULONG){
 C(NOTES(N));std::lock_guard<std::mutex> L(duplex::RecordLock);duplex::CaptureRecords++;
}
extern "C" void MtkCaptureAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *A){
 C(NOTES(N)&&A&&!duplex::CaptureMarker);*A={};
}
extern "C" void MtkCaptureAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){
 C(NOTES(N));duplex::CaptureMarker=0x100|Stage;if(Stage==MtkCaptureStageRun)duplex::CaptureRunMarks++;
}
extern "C" void MtkCaptureAttemptEnd(MTK_AUDIO_NOTES *N){C(NOTES(N));duplex::CaptureMarker=0;}
extern "C" void MtkFmCaptureRecord(MTK_AUDIO_NOTES *N,ULONG,NTSTATUS,ULONG,ULONG){C(NOTES(N)&&Irql==PASSIVE_LEVEL);duplex::FmRecords++;}
extern "C" void MtkFmCaptureAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *A){
 C(NOTES(N)&&A&&!duplex::FmMarker);*A={};
}
extern "C" void MtkFmCaptureAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){
 C(NOTES(N));duplex::FmMarker=0x100|Stage;if(Stage==MtkFmCaptureStageRun)duplex::FmRunMarks++;
}
extern "C" void MtkFmCaptureAttemptEnd(MTK_AUDIO_NOTES *N){C(NOTES(N));duplex::FmMarker=0;}
extern "C" NTSTATUS MtkCapturePinsVerify(MTK_CAPTURE_PINS_RESULT *R){C(R&&Irql==PASSIVE_LEVEL);memset(R,0,sizeof *R);return 0;}
extern "C" void MtkCaptureSleep(void *,uint32_t){C(Irql==PASSIVE_LEVEL&&!duplex::InExec);}
void KeFlushQueuedDpcs(){
 C(Irql==PASSIVE_LEVEL&&!duplex::InExec);std::lock_guard<std::mutex> L(duplex::DpcLock);duplex::Dequeued.clear();
}
NTSTATUS PcNewServiceGroup(PSERVICEGROUP *Out,PUNKNOWN O){C(!O);++duplex::LiveGroups;*Out=new duplex::Group;return 0;}
NTSTATUS PcNewPort(PPORT *Out,const GUID &Id){
 ++duplex::LivePorts;
 if(!memcmp(&Id,&duplex::WaveCyclicId,sizeof Id)){duplex::NewWave=new duplex::WavePort;*Out=duplex::NewWave;return 0;}
 C(!memcmp(&Id,&duplex::TopologyId,sizeof Id));duplex::NewTopo=new duplex::TopoPort;*Out=duplex::NewTopo;return 0;
}
NTSTATUS PcRegisterSubdevice(PDEVICE_OBJECT D,WCHAR *N,PUNKNOWN P){
 using namespace duplex;
 C(D==ExpectedDevice);std::string S;while(*N)S.push_back((char)*N++);
 if(RenderObjects+CaptureObjects>=PortClsMaxObjects){
  fprintf(stderr,"PortCls limit %u reached at %s\n",(unsigned)PortClsMaxObjects,S.c_str());
  return STATUS_INSUFFICIENT_RESOURCES;
 }
 ++CaptureObjects;P->AddRef();
 if(S=="MtkWaveIn"||S=="MtkWaveFm"){
  C(P==static_cast<IPort *>(NewWave));auto &E=S=="MtkWaveIn"?MicEp:FmEp;
  E.Wave=NewWave;NewWave->Registered=true;NewWave->Kind=S=="MtkWaveIn"?1:2;
 }else{
  C((S=="MtkTopologyMic"||S=="MtkTopologyFm")&&P==static_cast<IPort *>(NewTopo));
  auto &E=S=="MtkTopologyMic"?MicEp:FmEp;E.Topo=NewTopo;NewTopo->Registered=true;
 }
 return 0;
}
NTSTATUS PcRegisterPhysicalConnection(PDEVICE_OBJECT D,PUNKNOWN F,ULONG FP,PUNKNOWN T,ULONG TP){
 auto &E=duplex::ByTopology(F);
 C(D==ExpectedDevice&&F==static_cast<IPort *>(E.Topo)&&FP==1&&T==static_cast<IPort *>(E.Wave)&&TP==1&&!E.Linked);
 E.Linked=true;return 0;
}

namespace duplex {
// ---- the AFE ISR on the board's handler, wired as the real board does ----
NTSTATUS IsrRead(void *Ctx,ULONG A,ULONG *V){
 C(InExec&&Ctx==&Board->Mapping.Mapping&&V&&A<sizeof AfeRegs&&!(A&3));*V=AfeRegs[A/4];return 0;
}
NTSTATUS IsrWrite(void *Ctx,ULONG A,ULONG V){
 C(Ctx==&Board->Mapping.Mapping);
 if(A==0x3a8&&FailIsrClear.exchange(false))return STATUS_DEVICE_DATA_ERROR;
 return MtkAfeMappedWrite32(Ctx,A,V);
}
uint32_t &Reg(ULONG A){return AfeRegs[A/4];}
// One interrupt under the executor's lock, which the ISR shares with every
// register transaction: the AFE raises the status bits of Bits whose IRQ is
// on (AFE_IRQ_MCU_CON0) and the Spurious bits whatever their state, the line
// fires, then the spurious source deasserts by itself. The owners' attach
// invariants hold at every such point.
struct Fired {BOOLEAN Claimed;ULONG Spurious,Enabled,Selected,Left,Kept;bool Closed;};
Fired Raise(ULONG Bits,ULONG Spurious=0){
 struct Line {ULONG Bits,Spurious;Fired Out;} P={Bits,Spurious,{}};
 (void)Locked([](void *X)->NTSTATUS{
  auto Q=static_cast<Line *>(X);auto &H=Board->Irq.Owner.Handler;auto &O=Q->Out;
  // IRQ14 on only with the FM service attached; that only with IRQ14
  // routed to the AP and VUL2 on. IRQ13 on only with the microphone's.
  if(Reg(0x3a0)&0x4000u)C(H.FmService!=nullptr);
  if(H.FmService)C((Reg(0x3b4)&0x4000u)&&(Reg(0x1b00)&0x80000u));
  if(Reg(0x3a0)&0x2000u)C(H.CaptureService!=nullptr);
  Reg(0x3a4)|=(Q->Bits&Reg(0x3a0))|Q->Spurious;
  O.Spurious=Q->Spurious;O.Enabled=Reg(0x3b4);O.Selected=Reg(0x3b4)&Reg(0x3a4)&0x87ffffffu;
  O.Closed=InterlockedCompareExchange(&Board->Mapping.Mapping.AccessClosed,0,0)!=0;
  O.Claimed=MtkAfeDl1Interrupt(nullptr,&H);
  O.Left=Reg(0x3b4)&Reg(0x3a4)&0x87ffffffu;O.Kept=Reg(0x3a4)&Q->Spurious;
  Reg(0x3a4)&=~Q->Spurious;
  return STATUS_SUCCESS;
 },&P);
 return P.Out;
}
// A working ISR: claimed exactly when a routed status bit was set, every
// such bit cleared, an unrouted spurious bit neither claimed nor cleared;
// nothing touched while the adapter sleeps.
void Expect(const Fired &F){
 if(F.Closed){C(!F.Claimed&&F.Kept==F.Spurious);return;}
 C(F.Claimed==(F.Selected!=0)&&!F.Left&&F.Kept==(F.Spurious&~F.Enabled));
}
uint32_t Peek(volatile LONG &V){return (uint32_t)InterlockedCompareExchange(&V,0,0);}
// One IRQ13|IRQ14 period: claimed exactly when a capture runs, each running
// capture notified once, IRQ14 counted once.
void Pulse(bool MicRuns,bool FmRuns){
 auto &H=Board->Irq.Owner.Handler;
 const unsigned M=Notifies[1],F=Notifies[2];const uint32_t Events=Peek(H.Fm);
 auto R=Raise(0x6000u);Expect(R);
 C(!R.Closed&&R.Claimed==(MicRuns||FmRuns)&&Notifies[1]==M+(MicRuns?1u:0u)&&Notifies[2]==F+(FmRuns?1u:0u));
 C(Peek(H.Fm)==Events+(FmRuns?1u:0u)&&!Peek(H.Faulted));
}
// The storm: IRQ13/IRQ14 periods, unrouted or coinciding spurious IRQ14 and
// interrupts with no source, from their own thread while everything else runs.
struct Storm {unsigned Fired=0,Claimed=0,Irq14=0,Empty=0;};
void StormStep(Storm &S){
 const unsigned I=S.Fired++;
 const ULONG Bits=I%11==10?0:0x6000u,Spurious=I%5==4?0x4000u:0;
 auto R=Raise(Bits,Spurious);Expect(R);
 if(R.Claimed)S.Claimed++;else S.Empty++;
 if(!R.Closed&&(R.Selected&0x4000u))S.Irq14++;
 // No notification is ever refused: no service is closed while attached.
 auto &H=Board->Irq.Owner.Handler;C(!Peek(H.Faulted)&&!Peek(H.FmFaulted)&&!Peek(H.CaptureFaulted));
}
// ---- pins ----
// At: the state PortCls holds for the pin (m_DeviceState).
struct RenderPin {PMINIPORTWAVECYCLICSTREAM S=nullptr;PDMACHANNEL D=nullptr;PSERVICEGROUP G=nullptr;int At=KSSTATE_STOP;};
struct CapturePin {PMINIPORTWAVECYCLICSTREAM S=nullptr;PDMACHANNEL D=nullptr;PSERVICEGROUP G=nullptr;bool Running=false;};
// Read only: the runtime's records read it under StreamLock as a plain field.
LONG RenderReleases(){return __atomic_load_n(&Factory->Releases,__ATOMIC_SEQ_CST);}
// The render stream behind the export: MtkWaveCyclicStream's bound state
// machine as the runtime sees it (the real one runs in WaveCyclicStreamTest):
// adjacent states only, the contract around each step, a refused start or
// stop latched as a fault until the stream is released. Like the real one it
// is not reentrant: the exported stream has to run one state call at a time.
std::atomic<bool> InRenderState{false};int RenderState=KSSTATE_STOP;bool RenderFault=false;
NTSTATUS RenderSetState(KSSTATE To){
 C(Irql==PASSIVE_LEVEL&&!InRenderState.exchange(true));
 auto &K=Factory->Contract;const KSSTATE From=(KSSTATE)RenderState;NTSTATUS S=STATUS_SUCCESS;
 K.Observe(K.Context,From,To,STATUS_PENDING);
 if(RenderFault)S=STATUS_DEVICE_NOT_READY;
 else if(To!=From){
  if(To-From!=1&&From-To!=1)S=STATUS_INVALID_DEVICE_STATE;
  else if(From==KSSTATE_STOP)S=K.Prepare(K.Context);
  else if(To==KSSTATE_RUN||From==KSSTATE_RUN){
   S=To==KSSTATE_RUN?K.Ready(K.Context):K.Stopped(K.Context);RenderFault=S!=STATUS_SUCCESS;
  }
  if(S==STATUS_SUCCESS)RenderState=To;
 }
 K.Observe(K.Context,From,To,S);
 InRenderState=false;return S;
}
// A pin closed a moment ago may not be reclaimed yet: NewStream does it itself.
void RenderOpen(RenderPin &X){
 DeviceMutex Device;
 C(Provider.Create(Provider.Context,nullptr,nullptr,&X.S,&X.D,&X.G)==STATUS_SUCCESS&&X.S&&X.D&&X.G);
 RenderState=KSSTATE_STOP;RenderFault=false; // a new stream: the one before it was released
}
// portcls.sys (10.0.26100) CPortPinWaveCyclic::DistributeDeviceState: one
// state at a time; the first refused step turns the walk back to the state it
// started from, and what is refused on the way back is passed over. Skip is
// the pin's m_Suspended (SetDeviceState then leaves the stream alone), Told
// its m_CommandedState.
NTSTATUS Distribute(PMINIPORTWAVECYCLICSTREAM S,int From,int To,const std::atomic<bool> *Skip=nullptr,std::atomic<int> *Told=nullptr){
 NTSTATUS First=STATUS_SUCCESS;int At=From,Target=To;
 while(At!=Target){
  const int Next=At+(At<Target?1:-1);NTSTATUS R=STATUS_SUCCESS;
  if(!Skip||!*Skip){R=S->SetState((KSSTATE)Next);if(R>=0&&Told)*Told=Next;}
  if(R<0&&First>=0){First=R;Target=From;}else At=Next;
 }
 return First;
}
// A KS state request: PortCls holds its device mutex and keeps the pin's
// state when the request failed.
NTSTATUS RenderRun(RenderPin &X){
 DeviceMutex Device;NTSTATUS S=Distribute(X.S,X.At,KSSTATE_RUN);if(S>=0)X.At=KSSTATE_RUN;return S;
}
void RenderStop(RenderPin &X){
 DeviceMutex Device;C(Distribute(X.S,X.At,KSSTATE_STOP)==STATUS_SUCCESS);X.At=KSSTATE_STOP;
}
// PortCls closes a pin without its device mutex: the stream goes at once, the
// group and the channel with the pin's destructor, which may run after the
// next pin opened (Late).
template<class P> void Destroy(P &X){if(X.G)X.G->Release();if(X.D)X.D->Release();X={};}
template<class P> void Close(P &X,P *Late){X.S->Release();if(Late)*Late=X;else Destroy(X);X={};}
// The stream is released in the state it was left in (PortCls's own walk to
// STOP is the pin model's, below) and the worker thread reclaims it.
void RenderClose(RenderPin &X,RenderPin *Late=nullptr){ReclaimAt=RenderState;Close(X,Late);}
void AwaitRenderReclaim(LONG Count){
 auto End=std::chrono::steady_clock::now()+Patience;
 while(RenderReleases()<Count&&std::chrono::steady_clock::now()<End)std::this_thread::sleep_for(std::chrono::microseconds(200));
 C(RenderReleases()==Count&&!Factory->Published);
}
NTSTATUS CaptureOpen(CapturePin &X){
 DeviceMutex Device;return Mic->NewStream(&X.S,nullptr,0,0,TRUE,(PKSDATAFORMAT)F104.B,&X.D,&X.G);
}
NTSTATUS FmOpen(CapturePin &X){
 DeviceMutex Device;return Tuner->NewStream(&X.S,nullptr,0,0,TRUE,(PKSDATAFORMAT)F104.B,&X.D,&X.G);
}
// Microphone and FM pins alike.
NTSTATUS CaptureRun(CapturePin &X){
 DeviceMutex Device;NTSTATUS S=X.S->SetState(KSSTATE_ACQUIRE);
 if(S==STATUS_SUCCESS)S=X.S->SetState(KSSTATE_PAUSE);
 if(S==STATUS_SUCCESS)S=X.S->SetState(KSSTATE_RUN);
 X.Running=S==STATUS_SUCCESS;return S;
}
void CaptureStop(CapturePin &X){
 DeviceMutex Device;if(X.Running)C(X.S->SetState(KSSTATE_PAUSE)==STATUS_SUCCESS);
 X.Running=false;C(X.S->SetState(KSSTATE_ACQUIRE)==STATUS_SUCCESS&&X.S->SetState(KSSTATE_STOP)==STATUS_SUCCESS);
}
// Released while running or stopped: the stream's last release stops it,
// frees the service, leaves the ring to the owner and reopens admission.
void CaptureClose(CapturePin &X,CapturePin *Late=nullptr){Close(X,Late);}
bool RecordSince(size_t From,const std::function<bool(const MTK_RENDER_DIAG_RECORD &)> &Match){
 std::lock_guard<std::mutex> L(RenderLock);
 for(size_t I=From;I<Renders.size();I++)if(Match(Renders[I]))return true;
 return false;
}
bool RenderReasonSince(size_t From,uint32_t Reason){
 return RecordSince(From,[Reason](const MTK_RENDER_DIAG_RECORD &D){return D.Reason==Reason;});
}
bool MicOn(){
 std::lock_guard<std::mutex> L(ExecLock);
 return (AfeRegs[0x1b00/4]&0x80000000u)||(AfeRegs[0x3a0/4]&0x2000u)||Board->Irq.Owner.Handler.CaptureService;
}
// Any part of the FM path on: VUL2, IRQ14 on or routed, CONNSYS I2S, ASRC,
// the UL3 interconnect, the ASRC clock gate it cleared, the ISR's service.
bool FmOn(){
 std::lock_guard<std::mutex> L(ExecLock);
 return (Reg(0x1b00)&0x80000u)||(Reg(0x3a0)&0x4000u)||(Reg(0x3b4)&0x4000u)||(Reg(0xc78)&1u)||(Reg(0xc80)&1u)||
  (Reg(0x980)&4u)||(Reg(0x984)&8u)||!(Reg(0x004)&0x1000u)||Board->Irq.Owner.Handler.FmService;
}
bool FmRuns(){
 std::lock_guard<std::mutex> L(ExecLock);
 return (Reg(0x1b00)&0x80000u)&&(Reg(0x3a0)&0x4000u)&&(Reg(0x3b4)&0x4000u)&&(Reg(0xc78)&1u)&&(Reg(0xc80)&1u)&&
  !(Reg(0x004)&0x1000u)&&Board->Irq.Owner.Handler.FmService;
}
// Nothing left running, published or allocated by any pin; the microphone and
// the FM receiver each keep the ring of their first pin.
void CheckIdle(){
 C(!CodecOpen&&!MicOn()&&!FmOn()&&LiveChannels==2&&!LiveGroups&&!Factory->Published&&CodecOpens==CodecCloses);
 for(unsigned A=0;A<0x8000;A++)if(A!=0x23A0)C(Pmic[A]==PmicBase[A]);
}
// Runs on a fresh thread and must finish: a lock cycle or a wait one owner
// imposes on another fails here instead of hanging.
template<class F> void Within(F Fn){
 auto Done=std::async(std::launch::async,Fn);
 C(Done.wait_for(Patience)==std::future_status::ready);Done.get();
}
template<class P> void Until(P Ready){
 auto End=std::chrono::steady_clock::now()+Patience;
 while(!Ready()&&std::chrono::steady_clock::now()<End)std::this_thread::yield();
 C(Ready());
}
void SetPower(DEVICE_POWER_STATE S){DeviceMutex Device;POWER_STATE P={};P.DeviceState=S;Power->PowerChangeState(P);}
void StartAdapter(Resources &R,_IRP &Irp){
 // The ASRC clock gate starts set (AUDIO_TOP_CON1 bit 12), as at boot.
 std::memset(AfeRegs,0,sizeof AfeRegs);Reg(0x004)=0x1000u;
 const int Ports=LivePorts;MicEp=FmEp=Endpoint{};
 RenderObjects=R.ConnectionCount?2:0;
 C(!CaptureObjects);BoardUp=Closes;
 {DeviceMutex Device;C(InstalledStart(ExpectedDevice,&Irp,&R)==STATUS_SUCCESS);}
 C(CaptureObjects==4 && RenderObjects+CaptureObjects<=PortClsMaxObjects);
 // The microphone and then FM opened last in Start: all four filters
 // registered, each pair connected.
 for(auto E:{&MicEp,&FmEp})C(E->Wave&&E->Topo&&E->Wave->Registered&&E->Topo->Registered&&E->Linked&&E->Wave->Mini);
 C(MicEp.Wave->Kind==1&&FmEp.Wave->Kind==2&&LivePorts==Ports+4&&!FmMarker);
 Mic=MicEp.Wave->Mini;Mic->AddRef();Tuner=FmEp.Wave->Mini;Tuner->AddRef();
 Board=LastBoard;Factory=LastFactory;Provider=LastProvider;
 C(Board->Started);Board->Powered=Board->Lease=Board->Irq.Initialized=true;
 Board->Mapping.Mapping.VirtualBase=(void *)(uintptr_t)0x1000;
 // The ISR as the real board and interrupt owner wire it.
 auto &H=Board->Irq.Owner.Handler;
 H.IoContext=&Board->Mapping.Mapping;H.Read32=IsrRead;H.Write32=IsrWrite;H.DomainExclusive=true;
 H.AccessClosed=&Board->Mapping.Mapping.AccessClosed;H.Service=&Board->Irq.Owner.Service;
 C(PowerObject);Power=static_cast<IAdapterPowerManagement *>(PowerObject);
}
void DropFilters(){Mic->Release();Mic=nullptr;Tuner->Release();Tuner=nullptr;}
// The runtime and every capture object are gone, the worker has exited.
void CheckReleased(){
 RunThreads();
 C(!CaptureObjects&&!ThreadPins&&!PdoRefs&&!FrameworkLive&&!LivePorts&&!LiveChannels&&!LiveGroups&&!NotesHeld);
 C(!LiveWithTag(RuntimeTag)&&!LiveWithTag(CaptureTag)&&!LiveWithTag(FmTag)&&!CaptureMarker&&!FmMarker&&!AttemptMarker);
}
} // namespace duplex

int main(){
 using namespace duplex;
 PoolObserver=OnPool;MutexObserver=[](const void *M,bool H){Track(M,H);};RelSetState=RenderSetState;
 SpinObserver=[](const void *L,bool H){Track(L,H,true);};
 PmicReset();
 DRIVER_OBJECT Driver={};UNICODE_STRING Registry={};Resources R;
 alignas(16) unsigned char Extension[PORT_CLASS_DEVICE_EXTENSION_SIZE+sizeof(MTK_AUDIO_CYCLIC_DEVICE)]={};
 _DEVICE_OBJECT Device={Extension},Pdo={nullptr};_IRP StartIrp={};
 ExpectedDevice=&Device;AssociatedPdo=&Pdo;
 C(DriverEntry(&Driver,&Registry)==0&&InstalledAdd&&InstalledUnload);
 C(InstalledAdd(&Driver,ExpectedDevice)==0&&InstalledStart);
 PlatformStatus=0;AmplifierStartStatus=0;EndpointOpens=true;AmpProfiled=true;
 PowerInOpen=true;EarlyThread=true;ResumeVerify=true;KeepBoard=true;
 static int16_t Ring[480];FakeInfo={48000,4,3840,960,480,120,0x123400,KSSTATE_RUN,Ring};
 StartAdapter(R,StartIrp);
 C(LiveWithTag(RuntimeTag)==1&&LiveWithTag(CaptureTag)==1&&LiveWithTag(FmTag)==1);
 auto &H=Board->Irq.Owner.Handler;

 // Every order of {render, microphone, FM} x {open+RUN, close} (each close
 // after its open: 90 orders), each event on its own thread, closing after
 // a stop or in RUN, with one IRQ13|IRQ14 period after every event. The
 // first pins of the boot are marked (MtkStartAttempt, MtkCaptureAttempt,
 // MtkFmCaptureAttempt) and all three markers are held at once until each
 // stops.
 enum Event {RO,RC,CO,CC,FO,FC};
 std::vector<std::array<Event,6>> Orders;
 {
  std::array<Event,6> O={RO,RC,CO,CC,FO,FC};
  do{
   int At[6];for(int I=0;I<6;I++)At[O[I]]=I;
   if(At[RO]<At[RC]&&At[CO]<At[CC]&&At[FO]<At[FC])Orders.push_back(O);
  }while(std::next_permutation(O.begin(),O.end()));
  C(Orders.size()==90);
 }
 unsigned Sequences=0;Storm Stormed;
 for(bool Running: {false,true})for(auto &Order:Orders){
  RenderPin RP;CapturePin CP,FP;const LONG Released=RenderReleases();const bool First=!Sequences++;
  bool Open[3]={};
  for(Event E:Order){
   switch(E){
    case RO:Within([&]{RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);});Open[0]=true;break;
    case CO:Within([&]{C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS);});C(CodecOpen&&MicOn());Open[1]=true;break;
    case FO:Within([&]{C(FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);});C(FmRuns());Open[2]=true;break;
    case RC:Within([&]{if(!Running)RenderStop(RP);RenderClose(RP);});AwaitRenderReclaim(Released+1);Open[0]=false;break;
    case CC:Within([&]{if(!Running)CaptureStop(CP);CaptureClose(CP);});C(!CodecOpen&&!MicOn());Open[1]=false;break;
    case FC:Within([&]{if(!Running)CaptureStop(FP);CaptureClose(FP);});C(!FmOn());Open[2]=false;break;
   }
   Pulse(Open[1],Open[2]);
   if(First){
    C(AttemptMarker==(Open[0]?0x100u|MtkAudioStageSpeaker:0u));
    C(CaptureMarker==(Open[1]?0x100u|MtkCaptureStageRun:0u)&&FmMarker==(Open[2]?0x100u|MtkFmCaptureStageRun:0u));
   }
  }
  CheckIdle();
 }
 C(SpeakerMarks==1&&CaptureRunMarks==1&&FmRunMarks==1&&!AttemptMarker&&!CaptureMarker&&!FmMarker);

 // The real PortCls capture owner selects AIN1 from a ready headset and
 // both stream callbacks borrow the ADDA gate on the same adapter.
 WiredFixture=true;JackFlags=MTK_AUDIO_JACK_OUTPUT|MTK_AUDIO_JACK_MIC;
 for(bool CaptureFirst:{false,true}){
  const LONG Released=RenderReleases();
  const unsigned Unmutes=HeadphoneUnmutes;
  RenderPin RP;CapturePin CP;
  Pmic[0x239c]=0x64; // ACCDET-owned 2.6 V and low-power bits
  RenderOpen(RP);C(CaptureOpen(CP)==STATUS_SUCCESS);
  if(CaptureFirst){
   C(CaptureRun(CP)==STATUS_SUCCESS&&RenderRun(RP)==STATUS_SUCCESS);
  }else{
   C(RenderRun(RP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS);
  }
  C(HeadphoneUnmutes==Unmutes+1&&SharedCapturePower&&MicOn());
  C(Pmic[0x239c]==0x65&&Pmic[0x239a]==0&&Pmic[0x2388]==0x5481&&Pmic[0x238a]==0x5481);
  Pulse(true,false);
  if(CaptureFirst){
   CaptureStop(CP);C(Reg(0x124)&1);CaptureClose(CP);
   RenderStop(RP);RenderClose(RP);
  }else{
   RenderStop(RP);C(MicOn()&&(Reg(0x124)&1));Pulse(true,false);RenderClose(RP);
   CaptureStop(CP);CaptureClose(CP);
  }
  AwaitRenderReclaim(Released+1);
  C(!(Reg(0x124)&1)&&!SharedCapturePower&&Pmic[0x239c]==0x64);
  Pmic[0x239c]=0;CheckIdle();
 }
 JackFlags=0;JackEpoch++;WiredFixture=false;

 // All three concurrently, unsynchronized, under the storm: 60 render, 50
 // microphone and 50 FM cycles, alternately stopped first or closed in RUN.
 {
  const LONG Released=RenderReleases();std::atomic<bool> Go{false},Done{false};
  const unsigned M=Notifies[1],F=Notifies[2];const uint32_t Events=Peek(H.Fm);
  auto Renderer=std::async(std::launch::async,[&]{
   while(!Go)std::this_thread::yield();
   RenderPin Late;
   for(unsigned I=0;I<60;I++){RenderPin X;RenderOpen(X);Destroy(Late);C(RenderRun(X)==STATUS_SUCCESS);if(I%3)RenderStop(X);RenderClose(X,&Late);}
   Destroy(Late);
  });
  auto Recorder=std::async(std::launch::async,[&]{
   while(!Go)std::this_thread::yield();
   CapturePin Late;
   for(unsigned I=0;I<50;I++){CapturePin X;C(CaptureOpen(X)==STATUS_SUCCESS&&CaptureRun(X)==STATUS_SUCCESS);Destroy(Late);if(I%2)CaptureStop(X);CaptureClose(X,&Late);}
   Destroy(Late);
  });
  auto Receiver=std::async(std::launch::async,[&]{
   while(!Go)std::this_thread::yield();
   CapturePin Late;
   for(unsigned I=0;I<50;I++){CapturePin X;C(FmOpen(X)==STATUS_SUCCESS&&CaptureRun(X)==STATUS_SUCCESS);Destroy(Late);if(!(I%2))CaptureStop(X);CaptureClose(X,&Late);}
   Destroy(Late);
  });
  auto Storming=std::async(std::launch::async,[&]{
   Storm S;while(!Go)std::this_thread::yield();
   while(!Done){StormStep(S);std::this_thread::yield();}
   return S;
  });
  Go=true;
  for(auto *T:{&Renderer,&Recorder,&Receiver})C(T->wait_for(Patience)==std::future_status::ready);
  Renderer.get();Recorder.get();Receiver.get();Done=true;
  C(Storming.wait_for(Patience)==std::future_status::ready);auto S=Storming.get();
  C(S.Fired&&S.Fired==S.Claimed+S.Empty&&Peek(H.Fm)==Events+S.Irq14);
  C(Notifies[1]>=M&&Notifies[2]>=F);
  Stormed.Fired+=S.Fired;Stormed.Claimed+=S.Claimed;Stormed.Irq14+=S.Irq14;
  AwaitRenderReclaim(Released+60);CheckIdle();
 }

 // The same with the adapter going to D3 and back under the storm. Runs may
 // be refused in D3; once the D3 callback has returned no microphone or FM
 // RUN is live and the ISR touches nothing until D0.
 {
  const LONG Released=RenderReleases();std::atomic<bool> Stop{false};std::atomic<LONG> Pins{0};
  const uint32_t Events=Peek(H.Fm);
  auto Renderer=std::async(std::launch::async,[&]{
   RenderPin Late;
   while(!Stop){RenderPin X;RenderOpen(X);Destroy(Late);Pins++;(void)RenderRun(X);RenderStop(X);RenderClose(X,&Late);}
   Destroy(Late);
  });
  auto Recorder=std::async(std::launch::async,[&]{
   CapturePin Late;
   for(unsigned I=0;!Stop;I++){CapturePin X;C(CaptureOpen(X)==STATUS_SUCCESS);Destroy(Late);(void)CaptureRun(X);if(I%2)CaptureStop(X);CaptureClose(X,&Late);}
   Destroy(Late);
  });
  auto Receiver=std::async(std::launch::async,[&]{
   CapturePin Late;
   for(unsigned I=0;!Stop;I++){CapturePin X;C(FmOpen(X)==STATUS_SUCCESS);Destroy(Late);(void)CaptureRun(X);if(!(I%2))CaptureStop(X);CaptureClose(X,&Late);}
   Destroy(Late);
  });
  auto Storming=std::async(std::launch::async,[&]{
   Storm S;while(!Stop){StormStep(S);std::this_thread::yield();}
   return S;
  });
  for(unsigned I=0;I<40;I++){
   SetPower(PowerDeviceD3);
   for(unsigned K=0;K<50;K++){C(!CodecOpen&&!MicOn()&&!FmOn());std::this_thread::sleep_for(std::chrono::microseconds(20));}
   SetPower(PowerDeviceD0);
   std::this_thread::sleep_for(std::chrono::microseconds(500));
  }
  Stop=true;
  for(auto *T:{&Renderer,&Recorder,&Receiver})C(T->wait_for(Patience)==std::future_status::ready);
  Renderer.get();Recorder.get();Receiver.get();
  C(Storming.wait_for(Patience)==std::future_status::ready);auto S=Storming.get();
  C(S.Fired&&Peek(H.Fm)==Events+S.Irq14);
  Stormed.Fired+=S.Fired;Stormed.Claimed+=S.Claimed;Stormed.Irq14+=S.Irq14;
  AwaitRenderReclaim(Released+Pins);CheckIdle();
  // All three run again after the last D0.
  RenderPin RP;CapturePin CP,FP;
  Within([&]{
   RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);
   C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS&&FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);
  });
  C(DlRestores>0);Pulse(true,true);
  Within([&]{RenderStop(RP);RenderClose(RP);CaptureStop(CP);CaptureClose(CP);CaptureStop(FP);CaptureClose(FP);});
  AwaitRenderReclaim(Released+Pins+1);CheckIdle();
 }

 // Spurious IRQ14 and empty interrupts: an IRQ14 status while VUL2 is not
 // running is not routed, so it is never claimed or cleared and disturbs
 // neither the microphone nor the speaker; during D3 the ISR touches nothing.
 {
  const unsigned M=Notifies[1],F=Notifies[2];const uint32_t Unclaimed=Peek(H.Unclaimed),Events=Peek(H.Fm);
  auto Q=Raise(0,0x4000u);Expect(Q);C(!Q.Claimed&&Q.Kept==0x4000u&&Peek(H.Unclaimed)==Unclaimed+1);
  Q=Raise(0);Expect(Q);C(!Q.Claimed&&Peek(H.Unclaimed)==Unclaimed+2);
  CapturePin CP;Within([&]{C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS);});
  Q=Raise(0x6000u,0x4000u);Expect(Q);
  C(Q.Claimed&&Q.Selected==0x2000u&&Q.Kept==0x4000u&&Notifies[1]==M+1&&Notifies[2]==F&&Peek(H.Fm)==Events);
  Within([&]{SetPower(PowerDeviceD3);});
  const uint32_t Calls=Peek(H.Calls);
  Q=Raise(0x6000u,0x4000u);Expect(Q);C(Q.Closed&&Peek(H.Calls)==Calls+1&&Peek(H.Unclaimed)==Unclaimed+2);
  Within([&]{SetPower(PowerDeviceD0);});
  Within([&]{CaptureStop(CP);CaptureClose(CP);});
  C(Notifies[2]==F&&Peek(H.Fm)==Events&&!Peek(H.Faulted));CheckIdle();
 }

 // A refused IRQ14 notification stops only the FM capture's interrupt: the
 // microphone keeps its own, the ISR is not faulted, the record reports it
 // once the FM capture stops and its next RUN starts clean.
 {
  RenderPin RP;CapturePin CP,FP;const LONG Released=RenderReleases();const size_t Records=RenderCount();
  Within([&]{
   RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);
   C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS&&FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);
  });
  Pulse(true,true);
  // A service that refuses: the attached one swapped for a closed copy.
  MTK_WAVECYCLIC_SERVICE Closed={};WavePort Other;C(MtkWaveCyclicServiceAcquire(&Closed,&Other)==0);
  C(MtkWaveCyclicServiceClose(&Closed,[](void *)->NTSTATUS{return 0;},nullptr)==0);
  {std::lock_guard<std::mutex> L(ExecLock);C(H.FmService);H.FmService=&Closed;}
  const unsigned M=Notifies[1],F=Notifies[2];
  auto Q=Raise(0x6000u);Expect(Q);
  C(Q.Claimed&&!Peek(H.Faulted)&&Peek(H.FmFaulted)&&Notifies[1]==M+1&&Notifies[2]==F);
  {std::lock_guard<std::mutex> L(ExecLock);C(!H.FmService&&!(Reg(0x3a0)&0x4000u)&&(Reg(0x3a0)&0x2000u)&&H.CaptureService);}
  Pulse(true,false);
  Within([&]{CaptureStop(FP);});C(!FmOn());
  Until([&]{return RecordSince(Records,[](const MTK_RENDER_DIAG_RECORD &D){
   return D.Reason==MtkRenderDiagFm&&(D.Fm.Flags&MTK_RENDER_DIAG_FM_REFUSED)&&!(D.Fm.Flags&MTK_RENDER_DIAG_FM_RUNNING)&&D.Fm.Stops;});});
  const size_t Again=RenderCount();
  Within([&]{C(CaptureRun(FP)==STATUS_SUCCESS);});C(!Peek(H.FmFaulted));Pulse(true,true);
  Until([&]{return RecordSince(Again,[](const MTK_RENDER_DIAG_RECORD &D){
   return D.Reason==MtkRenderDiagFm&&(D.Fm.Flags&MTK_RENDER_DIAG_FM_RUNNING)&&!(D.Fm.Flags&MTK_RENDER_DIAG_FM_REFUSED);});});
  Within([&]{RenderStop(RP);RenderClose(RP);CaptureStop(CP);CaptureClose(CP);CaptureStop(FP);CaptureClose(FP);});
  AwaitRenderReclaim(Released+1);CheckIdle();
 }

 // A capture start held inside a PMIC lease call (its mutex and the lease
 // held) delays neither render NewStream, RUN, stop or the worker's reclaim
 // nor FM open, RUN, IRQ14, stop or close.
 {
  CapturePin CP;C(CaptureOpen(CP)==STATUS_SUCCESS);StallPmic=true;
  auto Starting=std::async(std::launch::async,[&]{return CaptureRun(CP);});
  Until([]{return PmicStalled.load();});
  const size_t Records=RenderCount();
  for(unsigned I=0;I<5;I++){
   const LONG Released=RenderReleases();RenderPin RP;CapturePin FP;
   Within([&]{RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);RenderStop(RP);RenderClose(RP);});AwaitRenderReclaim(Released+1);
   Within([&]{RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);RenderClose(RP);});AwaitRenderReclaim(Released+2);
   Within([&]{C(FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);});
   const unsigned F=Notifies[2];auto Q=Raise(0x4000u);Expect(Q);C(Q.Claimed&&Notifies[2]==F+1);
   Within([&]{if(I%2)CaptureStop(FP);CaptureClose(FP);});
  }
  // The worker kept writing MtkRenderDiag meanwhile (Release and FM records).
  Until([&]{return RenderReasonSince(Records,MtkRenderDiagRelease)&&RenderReasonSince(Records,MtkRenderDiagFm);});C(PmicStalled);
  {std::lock_guard<std::mutex> L(StallLock);StallPmic=false;}StallCv.notify_all();
  C(Starting.wait_for(Patience)==std::future_status::ready&&Starting.get()==STATUS_SUCCESS);
  Within([&]{CaptureStop(CP);CaptureClose(CP);});CheckIdle();
 }

 // A render reclaim parked inside StreamLock delays neither microphone nor
 // FM open, RUN, stop or close, nor the D3/D0 callbacks and both suspends.
 {
  RenderPin RP;Within([&]{RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);});
  const LONG Released=RenderReleases();HoldReclaim=true;
  Within([&]{RenderClose(RP);});Until([]{return InReclaim.load();});
  for(unsigned I=0;I<5;I++){
   CapturePin CP,FP;
   Within([&]{C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS);CaptureStop(CP);CaptureClose(CP);});
   Within([&]{C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS);CaptureClose(CP);});
   Within([&]{C(FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);CaptureStop(FP);CaptureClose(FP);});
   Within([&]{C(FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);CaptureClose(FP);});
  }
  CapturePin CP,FP;
  Within([&]{C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS&&FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);});
  Within([&]{SetPower(PowerDeviceD3);});C(!CodecOpen&&!MicOn()&&!FmOn());
  Within([&]{SetPower(PowerDeviceD0);});
  Within([&]{
   CaptureStop(CP);C(CaptureRun(CP)==STATUS_SUCCESS);CaptureClose(CP);
   CaptureStop(FP);C(CaptureRun(FP)==STATUS_SUCCESS);CaptureClose(FP);
  });
  C(InReclaim&&RenderReleases()==Released);
  HoldReclaim=false;AwaitRenderReclaim(Released+1);CheckIdle();
 }
 // A render pin closed in RUN while the device changes power. portcls.sys
 // (10.0.26100) CPortPinWaveCyclic::Close walks the stream to STOP through
 // DistributeDeviceState before it takes any port mutex, skips the stream of
 // a suspended pin, and turns back to the pin's state after a failed step;
 // only then does the pin leave the port's pin list and release the stream.
 // CPortWaveCyclic::PowerChangeNotify holds that list while each pin's
 // PowerNotify, under the port's control mutex, takes its stream to STOP (Dx,
 // before the adapter's callback) or back to the pin's state (D0, after it).
 // The two walks share no PortCls lock. The exported stream still runs one
 // SetState at a time, the release stops whatever the walks left on, and the
 // next pin plays.
 {
  struct ClosingPin {
   RenderPin R;std::mutex List;bool Listed=true;std::atomic<bool> Suspended{false};std::atomic<int> Told{KSSTATE_RUN};
   void PowerNotify(DEVICE_POWER_STATE To){
    std::lock_guard<std::mutex> L(List);if(!Listed)return;
    if(To!=PowerDeviceD0){
     Suspended=true;
     for(KSSTATE S:{KSSTATE_PAUSE,KSSTATE_ACQUIRE,KSSTATE_STOP})(void)R.S->SetState(S);
     Told=KSSTATE_STOP;return;
    }
    Suspended=false;
    for(int S=Told;S<KSSTATE_RUN;)(void)R.S->SetState((KSSTATE)++S);
    Told=KSSTATE_RUN;
   }
   void Close(){
    (void)Distribute(R.S,KSSTATE_RUN,KSSTATE_STOP,&Suspended,&Told);
    {std::lock_guard<std::mutex> L(List);Listed=false;}
    RenderClose(R);
   }
  };
  unsigned On,Off;{std::lock_guard<std::mutex> L(ExecLock);On=SpeakerEnables;Off=SpeakerDisables;}
  for(unsigned Round=0;Round<120;Round++){
   ClosingPin P;const LONG Released=RenderReleases();std::atomic<bool> Go{false};
   Within([&]{RenderOpen(P.R);C(RenderRun(P.R)==STATUS_SUCCESS);});
   auto Powering=std::async(std::launch::async,[&]{
    while(!Go)std::this_thread::yield();
    for(unsigned Late=Round%3;Late;Late--)std::this_thread::yield();
    {DeviceMutex Device;P.PowerNotify(PowerDeviceD3);}
    SetPower(PowerDeviceD3);SetPower(PowerDeviceD0);
    {DeviceMutex Device;P.PowerNotify(PowerDeviceD0);}
   });
   auto Closing=std::async(std::launch::async,[&]{
    while(!Go)std::this_thread::yield();
    for(unsigned Late=Round%5;Late;Late--)std::this_thread::yield();
    P.Close();
   });
   Go=true;
   for(auto *T:{&Powering,&Closing}){C(T->wait_for(Patience)==std::future_status::ready);T->get();}
   AwaitRenderReclaim(Released+1);CheckIdle();
   {std::lock_guard<std::mutex> L(ExecLock);C(SpeakerEnables>On&&SpeakerEnables-On==SpeakerDisables-Off);}
   RenderPin Next;Within([&]{RenderOpen(Next);C(RenderRun(Next)==STATUS_SUCCESS);RenderStop(Next);RenderClose(Next);});
   AwaitRenderReclaim(Released+2);
  }
 }
 C(LiveWithTag(RuntimeTag)==1&&LiveWithTag(CaptureTag)==1&&LiveWithTag(FmTag)==1);
 DropFilters();
 C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS);CheckReleased();
 C(RenderLast().Reason==MtkRenderDiagClose);

 // Device release with microphone and FM pins open in RUN: the pins are
 // closed before the release, after it (the runtime outlives the pins and
 // the worker exits on its last reference) or concurrently with it.
 for(unsigned Variant=0;Variant<3;Variant++)for(unsigned Rep=0;Rep<3;Rep++){
  StartAdapter(R,StartIrp);
  RenderPin RP;CapturePin CP,FP;const LONG Released=RenderReleases();
  Within([&]{
   RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);
   C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS&&FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);
  });
  Within([&]{RenderStop(RP);RenderClose(RP);});AwaitRenderReclaim(Released+1);
  auto Slot=DeviceState(ExpectedDevice);
  if(Variant==0){
   Within([&]{CaptureClose(CP);CaptureClose(FP);});C(MtkAudioCyclicRelease(Slot)==STATUS_SUCCESS);
  }else if(Variant==1){
   C(MtkAudioCyclicRelease(Slot)==STATUS_SUCCESS&&!Slot->Runtime);
   // Stopped and withdrawn; the filters refuse a new pin; still allocated.
   C(!CodecOpen&&!MicOn()&&!FmOn());
   for(auto E:{&MicEp,&FmEp})C(!E->Wave->Registered&&!E->Linked);
   CapturePin Late;C(CaptureOpen(Late)!=STATUS_SUCCESS&&!Late.S);C(FmOpen(Late)!=STATUS_SUCCESS&&!Late.S);
   C(LiveWithTag(RuntimeTag)==1&&LiveWithTag(CaptureTag)==1&&LiveWithTag(FmTag)==1);
   Within([&]{CaptureClose(CP);CaptureClose(FP);});
  }else{
   auto Closing=std::async(std::launch::async,[&]{CaptureClose(CP);CaptureClose(FP);});
   C(MtkAudioCyclicRelease(Slot)==STATUS_SUCCESS);
   C(Closing.wait_for(Patience)==std::future_status::ready);Closing.get();
  }
  DropFilters();CheckReleased();
  C(!CodecOpen&&CodecOpens==CodecCloses);
 }

 // A faulted ISR (a status clear that failed) cannot storm: it turns IRQ0,
 // IRQ13 and IRQ14 off and clears every selected bit, notifies no one from
 // then on, the record reports it, and every owner still stops and closes.
 {
  StartAdapter(R,StartIrp);auto &G=Board->Irq.Owner.Handler;
  RenderPin RP;CapturePin CP,FP;const LONG Released=RenderReleases();const size_t Records=RenderCount();
  Within([&]{
   RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);
   C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS&&FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);
  });
  Pulse(true,true);
  FailIsrClear=true;
  auto Q=Raise(0x6000u);
  C(Q.Claimed&&!Q.Left&&Peek(G.Faulted)&&!FailIsrClear);
  {std::lock_guard<std::mutex> L(ExecLock);C(!(Reg(0x3a0)&0x6001u)&&!(Reg(0x3a4)&0x6000u));}
  const unsigned M=Notifies[1],F=Notifies[2];
  for(unsigned I=0;I<200;I++){
   Q=Raise(0x6000u,I%2?0x4000u:0);
   // Nothing is raised with every IRQ off; a routed spurious bit is cleared.
   C(Q.Claimed==(Q.Selected!=0)&&!Q.Left&&Q.Selected==(I%2?0x4000u:0));
  }
  C(Notifies[1]==M&&Notifies[2]==F);
  Within([&]{RenderStop(RP);RenderClose(RP);CaptureStop(CP);CaptureClose(CP);CaptureStop(FP);CaptureClose(FP);});
  AwaitRenderReclaim(Released+1);CheckIdle();
  Until([&]{return RecordSince(Records,[](const MTK_RENDER_DIAG_RECORD &D){
   return D.Reason==MtkRenderDiagFm&&(D.Flags&MTK_RENDER_DIAG_IRQ_FAULTED)&&D.IrqLastError==(uint32_t)STATUS_DEVICE_DATA_ERROR;});});
  DropFilters();
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS);CheckReleased();
 }

 // Hostless speech through the actual FDO dispatch, power and capture
 // owner on a fresh adapter. No render/capture DMA pin is needed.
 {
  SpeechFixture=true;WiredFixture=true;
  StartAdapter(R,StartIrp);Reg(0x010)=1;Reg(0x53c)=0x4e;
  FILE_OBJECT A={},B={};
  auto Command=[&](FILE_OBJECT &File,ULONG Action,ULONG Rate=0,ULONG Flags=0,
                   ULONG Size=sizeof(MTK_SPEECH_REQUEST),ULONG Version=1)->NTSTATUS{
   MTK_SPEECH_REQUEST Request={Version,Action,Rate,Flags};
   _IRP I={};I.Stack.FileObject=&File;I.AssociatedIrp.SystemBuffer=&Request;
   I.RequestorMode=UserMode;I.Tail.Overlay.Thread=PsGetCurrentThread();
   I.Stack.Parameters.DeviceIoControl={IOCTL_MTK_SPEECH,Size,0};
   const auto Before=Completed;
   NTSTATUS Status=Driver.MajorFunction[IRP_MJ_DEVICE_CONTROL](ExpectedDevice,&I);
   C(I.IoStatus.Status==Status&&!I.IoStatus.Information&&Completed==Before+1);
   return Status;
  };
  auto Start=[&](){return Command(A,MTK_SPEECH_START,48000,MTK_SPEECH_MD1_PCM2_READY|MTK_SPEECH_SPEAKER);};
  auto Idle=[&](){
   C(!CodecOpen&&!SharedCapturePower&&!HeadphoneObject.Open&&!MicOn()&&!FmOn());
   C(!Reg(0x20)&&!Reg(0x24)&&!Reg(0x2c)&&!Reg(0x30)&&!Reg(0x460)&&!Reg(0x464));
   C(Reg(0x53c)==0x4e&&!(Reg(0x114)&1)&&!(Reg(0x124)&1)&&!Reg(0x470)&&!Reg(0x474));
  };
  auto End=[&](FILE_OBJECT &File,ULONG Major){
   _IRP I={};I.Stack.FileObject=&File;
   const unsigned Before=Forwarded;
   C(Driver.MajorFunction[Major](ExpectedDevice,&I)==DispatchStatus&&Forwarded==Before+1);
  };
  C(Start()==STATUS_ACCESS_DENIED);SpeechAdmin=true;
  SpeechRestricted=true;C(Start()==STATUS_ACCESS_DENIED);SpeechRestricted=false;
  SpeechImpersonating=true;C(Start()==STATUS_ACCESS_DENIED);SpeechImpersonating=false;
  C(Command(A,MTK_SPEECH_START,48000,3,15)==STATUS_INVALID_PARAMETER);
  C(Command(A,MTK_SPEECH_START,48000,3,16,2)==STATUS_INVALID_PARAMETER);
  C(Command(A,MTK_SPEECH_START,48000,7)==STATUS_INVALID_PARAMETER);
  C(Command(A,MTK_SPEECH_START,48000,2)==STATUS_NOT_SUPPORTED);
  C(Command(A,MTK_SPEECH_START,16000,3)==STATUS_NOT_SUPPORTED);
  C(Command(A,MTK_SPEECH_START,48000,1)==STATUS_DEVICE_NOT_READY);
  A.Flags=FO_CLEANUP_COMPLETE;C(Start()==STATUS_DEVICE_NOT_READY);A.Flags=0;
  AmpProfiled=false;C(Start()==STATUS_DEVICE_NOT_READY);AmpProfiled=true;
  Reg(0x53c)|=1;C(Start()!=0&&Reg(0x53c)==0x4f);Reg(0x53c)=0x4e;Idle();
  AmpUpStatus=STATUS_IO_TIMEOUT;C(Start()==STATUS_IO_TIMEOUT);AmpUpStatus=0;Idle();
  C(!Command(A,MTK_SPEECH_PROBE,0,MTK_SPEECH_SPEAKER));Idle();
  C(Command(A,MTK_SPEECH_PROBE,0,0)==STATUS_DEVICE_NOT_READY);Idle();
  C(Command(A,MTK_SPEECH_PROBE,48000,3)==STATUS_INVALID_PARAMETER);Idle();
  C(!Start());Clock+=36000000;
  C(Command(A,MTK_SPEECH_CHECK)!=0);Idle();
  C(!Start()&&CodecOpen&&Reg(0x53c)==0x5f);
  Clock+=20000000;C(!Command(A,MTK_SPEECH_CHECK));
  Clock+=20000000;C(!Command(A,MTK_SPEECH_CHECK));
  C(Reg(0x20)==0x4020&&Reg(0x24)==0x4040&&Reg(0x460)==8&&Reg(0x464)==16);
  C(!Reg(0x470)&&!Reg(0x474)&&!Reg(0x1b00)&&!MicOn()&&Pmic[0x239a]==0x21);
  C(Start()==STATUS_DEVICE_BUSY&&Command(B,MTK_SPEECH_STOP)==STATUS_DEVICE_BUSY);
  End(B,IRP_MJ_CLEANUP);C(!Command(A,MTK_SPEECH_CHECK));
  C(!Command(A,MTK_SPEECH_MUTE)&&!Reg(0x460)&&!Reg(0x464)&&Reg(0x20)==0x4020);
  C(!Command(A,MTK_SPEECH_UNMUTE)&&Reg(0x460)==8&&Reg(0x464)==16);
  C(Factory->Contract.Ready(Factory->Contract.Context)==STATUS_DEVICE_BUSY);
  C(!Factory->Contract.Stopped(Factory->Contract.Context)&&!Command(A,MTK_SPEECH_CHECK));
  CapturePin Blocked;C(!CaptureOpen(Blocked)&&CaptureRun(Blocked)==STATUS_DEVICE_BUSY);CaptureClose(Blocked);
  End(A,IRP_MJ_CLEANUP);Idle();C(Command(A,MTK_SPEECH_CHECK)!=0);
  C(!Start());End(A,IRP_MJ_CLOSE);Idle();
  C(!Start());AmpDownStatus=STATUS_IO_TIMEOUT;
  C(Command(A,MTK_SPEECH_STOP)==STATUS_IO_TIMEOUT&&Start()==STATUS_DEVICE_BUSY);
  AmpDownStatus=0;C(!Command(A,MTK_SPEECH_STOP));Idle();
  JackFlags=MTK_AUDIO_JACK_OUTPUT|MTK_AUDIO_JACK_MIC;JackEpoch++;
  C(Start()==STATUS_DEVICE_NOT_READY);
  C(Command(A,MTK_SPEECH_START,48000,1)==STATUS_DEVICE_NOT_READY);Idle();
  Pmic[0x239c]=0x64;
  C(!Command(A,MTK_SPEECH_START,48000,1)&&HeadphoneObject.Enabled&&Pmic[0x239c]==0x65);
  C(Reg(0x2c)==0x4020&&Reg(0x30)==0x4040&&!Reg(0x20)&&!Reg(0x24));
  JackFlags=0;JackEpoch++;
  C(Command(A,MTK_SPEECH_CHECK)!=0&&Pmic[0x239c]==0x64);Idle();Pmic[0x239c]=0;
  C(!Start());SetPower(PowerDeviceD3);Idle();
  C(Start()==STATUS_DEVICE_NOT_READY);
  SetPower(PowerDeviceD0);C(Command(A,MTK_SPEECH_CHECK)!=0);Idle();
  C(!Start());C(!Command(A,MTK_SPEECH_STOP));Idle();
  // Normal render and microphone work again after the call.
  RenderPin RP;CapturePin CP;const LONG Released=RenderReleases();
  RenderOpen(RP);C(!RenderRun(RP)&&Start()==STATUS_DEVICE_BUSY);
  RenderStop(RP);RenderClose(RP);AwaitRenderReclaim(Released+1);
  C(!CaptureOpen(CP)&&!CaptureRun(CP)&&Start()!=0&&MicOn());
  CaptureStop(CP);CaptureClose(CP);Idle();
  C(!Start());
  _IRP StopIrp={};StopIrp.Stack.MinorFunction=IRP_MN_STOP_DEVICE;
  C(Driver.MajorFunction[IRP_MJ_PNP](ExpectedDevice,&StopIrp)==DispatchStatus);
  Idle();C(Start()==STATUS_DEVICE_NOT_READY);
  DropFilters();
  C(!MtkAudioCyclicRelease(DeviceState(ExpectedDevice)));CheckReleased();
  C(!CodecOpen&&CodecOpens==CodecCloses&&Reg(0x53c)==0x4e);
  SpeechFixture=false;WiredFixture=false;SpeechAdmin=false;
  printf("Speech IOCTL: access, ownership, jack loss, mute, rollback, duplex exclusion, D3 and release passed\n");
 }

 // AFE0._CRS contains no SPB connections when I2T1 is not ready. The
 // two independent capture paths must still work, including across D3.
 {
  auto Opens=AmplifierOpens,Reads=AmplifierReads,Enables=SpeakerEnables;
  R.ConnectionCount=0;EndpointOpens=false;
  StartAdapter(R,StartIrp);
  CapturePin CP,FP;
  C(CaptureOpen(CP)==STATUS_SUCCESS && CaptureRun(CP)==STATUS_SUCCESS);
  C(FmOpen(FP)==STATUS_SUCCESS && CaptureRun(FP)==STATUS_SUCCESS);
  C(MicOn()&&FmOn());
  SetPower(PowerDeviceD3);
  C(!MicOn()&&!FmOn());
  SetPower(PowerDeviceD0);
  CaptureStop(CP);CaptureStop(FP);
  C(CaptureRun(CP)==STATUS_SUCCESS && CaptureRun(FP)==STATUS_SUCCESS);
  CaptureClose(CP);CaptureClose(FP);
  C(AmplifierOpens==Opens && AmplifierReads==Reads && SpeakerEnables==Enables);
  DropFilters();
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS);CheckReleased();
  R.ConnectionCount=2;EndpointOpens=true;
 }

 // Surprise removal with the speaker, microphone and FM running and a period
 // of each latched: the AFE is not stopped on this path, so the runtime turns
 // IRQ0, IRQ13 and IRQ14 off and clears their status under the interrupt
 // lock before it publishes the removal. In a child: the removed adapter is
 // quarantined, never released.
 {
  pid_t Child=fork();C(Child>=0);
  if(!Child){
   StartAdapter(R,StartIrp);
   RenderPin RP;CapturePin CP,FP;
   Within([&]{
    RenderOpen(RP);C(RenderRun(RP)==STATUS_SUCCESS);
    C(CaptureOpen(CP)==STATUS_SUCCESS&&CaptureRun(CP)==STATUS_SUCCESS&&FmOpen(FP)==STATUS_SUCCESS&&CaptureRun(FP)==STATUS_SUCCESS);
   });
   {
    std::lock_guard<std::mutex> L(ExecLock);
    C((Reg(0x3a0)&0x6000u)==0x6000u);
    Reg(0x3a0)|=1u;Reg(0x3b4)|=1u;Reg(0x3a4)|=0x6001u; // DL1 IRQ0 on and routed, all three latched
   }
   C(MtkAudioCyclicSurpriseRemove(DeviceState(ExpectedDevice))==STATUS_DEVICE_NOT_READY);
   C(Removals==1&&RemovedOn==0&&RemovedPending==0);
   _exit(0);
  }
  int Status=0;C(waitpid(Child,&Status,0)==Child&&WIFEXITED(Status)&&WEXITSTATUS(Status)==0);
 }

 // Lock graph over everything above.
 {
  std::lock_guard<std::mutex> G(GraphLock);
  bool RuntimeExec=false,RuntimeNested=false,CaptureExec=false,CapturePmic=false,FmExec=false,FmSpin=false,ExportRuntime=false;
  std::set<ULONG> UnderDevice;
  const ULONG Owners[3]={RuntimeTag,CaptureTag,FmTag};
  std::map<Node,std::vector<Node>> Next;
  for(auto &E:Edges){
   const ULONG A=E.first.second,B=E.second.second;
   C(A!=ExecClass&&A!=PmicClass&&A!=SpinClass);        // leaves
   for(ULONG X:Owners)for(ULONG Y:Owners)C(X==Y||!(A==X&&B==Y)); // the owners never nest
   C(!(A==FmTag&&B==PmicClass));                        // FM never takes the PMIC lease
   C(B!=DeviceClass);                                   // nothing held while a filter is withdrawn
   // The exported stream's state mutex comes first: waited for with nothing
   // but PortCls's own locks held, then the runtime's locks, never a capture's.
   C(B!=ExportTag||A==DeviceClass);C(!(A==ExportTag&&(B==CaptureTag||B==FmTag)));
   ExportRuntime|=A==ExportTag&&B==RuntimeTag;
   if(A==DeviceClass)UnderDevice.insert(B);
   RuntimeExec|=A==RuntimeTag&&B==ExecClass;RuntimeNested|=A==RuntimeTag&&B==RuntimeTag;
   CaptureExec|=A==CaptureTag&&B==ExecClass;CapturePmic|=A==CaptureTag&&B==PmicClass;
   FmExec|=A==FmTag&&B==ExecClass;FmSpin|=A==FmTag&&B==SpinClass;
   Next[E.first].push_back(E.second);
  }
  C(RuntimeExec&&RuntimeNested&&CaptureExec&&CapturePmic&&FmExec&&FmSpin&&FmShadowUnderRuntime&&ExportRuntime);
  for(ULONG X:Owners)C(UnderDevice.count(X));           // each owner's lock is waited for under it
  C(UnderDevice.count(ExportTag));
  // No cycle (DFS colouring).
  std::map<Node,int> Mark;
  std::function<void(const Node &)> Visit=[&](const Node &N){
   Mark[N]=1;
   for(auto &M:Next[N]){C(Mark[M]!=1);if(!Mark[M])Visit(M);}
   Mark[N]=2;
  };
  for(auto &E:Next)if(!Mark[E.first])Visit(E.first);
  printf("Duplex lock graph: %zu edges, no cycle; runtime, microphone and FM locks never nested nor held during a withdrawal, spin locks are leaves\n",Edges.size());
 }
 for(auto E:HostEvents)delete E;for(auto L:HostLocks)delete L;for(auto M:HostMutexes)delete M;
 MutexObserver=nullptr;SpinObserver=nullptr;
 InstalledUnload(&Driver);C(Unloaded==1&&!DriverOwner.Driver);
 printf("Audio duplex: %u checks; %u ordered sequences of speaker, microphone and FM, concurrent and D3/D0 under an "
  "IRQ13/IRQ14 storm (%u interrupts, %u claimed, %u IRQ14), spurious, refused and faulted IRQ14, stalled lease, "
  "parked reclaim, render pin closed against a power change, release with open captures\n",
  Checks.load(),Sequences,Stormed.Fired,Stormed.Claimed,Stormed.Irq14);
}
