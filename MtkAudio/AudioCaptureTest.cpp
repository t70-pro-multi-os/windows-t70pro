// SPDX-License-Identifier: BSD-2-Clause-Patent
/* AudioCapture + CaptureMiniport + MicTopology with the real uplink, VUL12,
 * memif, service, buffer and ISR code, against a PortCls model, an AFE
 * register model under a modelled interrupt lock, and a PMIC codec model. */
#include "AudioCapture.h"
#include "CaptureMiniport.h"
#include "MicTopology.h"
extern "C" {
#include "CaptureKernel.h"
#include "CaptureUplink.h"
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
constexpr uint32_t NoFault=UINT32_MAX; // offset 0 and PMIC 0 are real registers
static uint32_t FailAfeWrite=NoFault,AgentStuck;static bool IrqLocked;static std::mutex IrqLock;
static NTSTATUS AfeRead(void *Ctx,ULONG O,ULONG *V){
 C(Ctx==&Afe&&IrqLocked);
 if(O==0x380)*V=(ULONG)(Cursor>>32);else if(O==0x384)*V=(ULONG)Cursor;else *V=Afe[O];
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
// ---- PMIC codec model ----
static uint16_t Pmic[0x8000],PmicBase[0x8000];static bool CodecOpen;static unsigned CodecTries,CodecOpens,CodecCloses;
static NTSTATUS CodecOpenStatus,CodecCloseStatus;
static BOOLEAN SharedCodecFixture;static uint32_t FailPmicAt=NoFault;static char CodecToken;
static void PmicReset(){
 memset(Pmic,0,sizeof Pmic);
 Pmic[0x2422]=0x0010;Pmic[0x220C]=0x0006;Pmic[0x2292]=0x00AD;Pmic[0x22CC]=0x3000;Pmic[0x1AC4]=1;Pmic[0x0030]=0x0FF0;
 Pmic[0x23A0]=0x0A0A;memcpy(PmicBase,Pmic,sizeof Pmic);
}
extern "C" NTSTATUS MtkCaptureCodecOpen(MTK_AUDIO_CODEC_POWER *Power,MTK_CAPTURE_CODEC **Out){
 C(!Power&&Out&&Irql==0&&!CodecOpen);++CodecTries;*Out=nullptr;if(CodecOpenStatus)return CodecOpenStatus;
 CodecOpen=true;++CodecOpens;*Out=(MTK_CAPTURE_CODEC *)&CodecToken;return 0;
}
extern "C" NTSTATUS MtkCaptureCodecClose(MTK_CAPTURE_CODEC *H){
 C(H==(MTK_CAPTURE_CODEC *)&CodecToken&&CodecOpen);if(CodecCloseStatus)return CodecCloseStatus;
 CodecOpen=false;++CodecCloses;return 0;
}
extern "C" BOOLEAN MtkCaptureCodecShared(const MTK_CAPTURE_CODEC *Codec){
 C(Codec==(MTK_CAPTURE_CODEC *)&CodecToken&&CodecOpen);return SharedCodecFixture;
}
extern "C" int32_t MtkCaptureCodecUpdate(void *H,uint32_t A,uint32_t M,uint32_t V){
 C(H==&CodecToken&&CodecOpen&&A<0x8000&&!IrqLocked);if(FailPmicAt==A){FailPmicAt=NoFault;return STATUS_IO_TIMEOUT;}
 Pmic[A]=(uint16_t)((Pmic[A]&~M)|(V&M));return 0;
}
extern "C" int32_t MtkCaptureCodecRead(void *H,uint32_t A,uint32_t *V){
 C(H==&CodecToken&&CodecOpen&&A<0x8000&&V);*V=Pmic[A];return 0;
}
// ---- records, marker, pins, sleep ----
static struct {ULONG Stage;NTSTATUS Status;ULONG Location,Value;unsigned Count;} Last,Interrupted;
static ULONG Marker;static unsigned RunMarks,MarkEnds;static NTSTATUS PinsStatus;static std::vector<uint32_t> Sleeps;
static struct _DEVICE_OBJECT Device;
// The notes: an opaque handle here (AudioAttemptTest.c has the real ones).
static int NotesToken;static MTK_AUDIO_NOTES *const Notes=(MTK_AUDIO_NOTES *)&NotesToken;
extern "C" void MtkCaptureRecord(MTK_AUDIO_NOTES *N,ULONG Stage,NTSTATUS S,ULONG L,ULONG V){
 C(N==Notes);Last={Stage,S,L,V,Last.Count+1};if(Stage==MtkCaptureStageInterrupted)Interrupted=Last;
}
// The registry side has its own test (AudioAttemptTest.c).
extern "C" void MtkCaptureAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *A){
 C(N==Notes&&A);A->Previous=Marker;A->Result=Marker?MtkAudioAttemptRetried:MtkAudioAttemptClean;A->Retry=Marker?3:0;
}
extern "C" void MtkCaptureAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){C(N==Notes);Marker=0x100|Stage;if(Stage==MtkCaptureStageRun)++RunMarks;}
extern "C" void MtkCaptureAttemptEnd(MTK_AUDIO_NOTES *N){C(N==Notes);Marker=0;++MarkEnds;}
extern "C" NTSTATUS MtkCapturePinsVerify(MTK_CAPTURE_PINS_RESULT *R){
 C(R&&Irql==0);memset(R,0,sizeof *R);
 if(PinsStatus){R->Code=MtkCapturePinsMode;R->Pin=175;R->Offset=0x350;R->Value=0x30000;return PinsStatus;}
 return 0;
}
extern "C" void MtkCaptureSleep(void *,uint32_t Us){C(Irql==0&&!IrqLocked);Sleeps.push_back(Us);}
// ---- PortCls model ----
static unsigned Notifies,RenderNotifies;static int LiveChannels,LiveGroups,FreedBuffers;static int BaseGroups;static uint64_t Physical=0x40000000;
// portcls.sys CServiceGroup: Notify only queues the group's DPC, which takes
// the spin lock inside the group. The destructor removes a queued DPC and does
// not wait for one another CPU has dequeued: every notified group has such a
// DPC until KeFlushQueuedDpcs returns.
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
 volatile LONG Refs=1;unsigned Calls=0;NTSTATUS Status=0;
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
static WavePort *Wave;static TopoPort *Topo;static unsigned Unregisters,Unlinks;static NTSTATUS FailRegister;static int FailRegisterAt;
static std::vector<std::string> Names;static bool Linked;
NTSTATUS Unregister::UnregisterSubdevice(PDEVICE_OBJECT D,PUNKNOWN P){
 C(!HostHeld);std::lock_guard<std::recursive_mutex> L(DeviceMutex);
 C(D==&Device);++Calls;++Unregisters;if(Status)return Status;
 if(P==static_cast<IPort *>(Wave)){C(Wave->Registered);Wave->Registered=false;}
 else {C(P==static_cast<IPort *>(Topo)&&Topo->Registered);Topo->Registered=false;}
 P->Release();return 0;
}
NTSTATUS Unlink::UnregisterPhysicalConnection(PDEVICE_OBJECT D,PUNKNOWN F,ULONG FP,PUNKNOWN T,ULONG TP){
 C(D==&Device&&F==static_cast<IPort *>(Topo)&&FP==1&&T==static_cast<IPort *>(Wave)&&TP==1&&Linked);Linked=false;++Unlinks;return 0;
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
 if(S=="MtkWaveIn"){C(P==static_cast<IPort *>(Wave));Wave->Registered=true;}
 else {C(S=="MtkTopologyMic"&&P==static_cast<IPort *>(Topo));Topo->Registered=true;}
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
static MTK_CAPTURE_CODEC *ProbeCleanup;
static MTK_AUDIO_CAPTURE_PLATFORM Platform(){
 MTK_AUDIO_CAPTURE_PLATFORM P={&Device,Notes,{&Afe,AfeRead,AfeWrite},&IrqToken,Execute,Observe,&Handler,Access,&AccessToken};
 P.ProbeCleanup=&ProbeCleanup;return P;
}
static void Reset(){
 SharedCodecFixture=FALSE;
 Afe.clear();Cursor=0;AfeWrites.clear();FailAfeWrite=NoFault;AgentStuck=0;RefuseExecute=RefuseObserve=0;
 PmicReset();CodecOpenStatus=CodecCloseStatus=0;FailPmicAt=NoFault;AccessStatus=0;PinsStatus=0;Sleeps.clear();
 Last={};Marker=0;FailRegister=0;FailRegisterAt=0;Names.clear();ChannelFailures=0;BoardClosed=false;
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
static bool PoweredDown(){
 for(unsigned A=0;A<0x8000;A++)if(A!=0x23A0&&Pmic[A]!=PmicBase[A])return false;
 return !CodecOpen&&!(Afe[0x1b00]&0x80000000u)&&!(Afe[0x3a0]&0x2000u)&&!Handler.CaptureService;
}
static bool Running(){
 return CodecOpen&&Pmic[0x239A]==0x0021&&Pmic[0x2388]==0x5441&&Pmic[0x238A]==0x5441&&
  (Afe[0x1b00]&0x80000000u)&&(Afe[0x3a0]&0x2000u)&&(Afe[0x3b4]&0x2000u)&&Handler.CaptureService;
}
static MTK_CAPTURE_INPUT InputFixture;
static NTSTATUS SelectInputFixture(void *Context,MTK_CAPTURE_INPUT *Input){
 C(Context==&AccessToken&&Input);
 *Input=InputFixture;return STATUS_SUCCESS;
}
static MtkAudioCapture *OpenCapture(){
 MtkAudioCapture *M=nullptr;C(MtkAudioCaptureOpen(&M,&Irp,&Adapter,&List,Platform())==0&&M);
 C(Wave&&Topo&&Wave->Registered&&Topo->Registered&&Linked&&Wave->Mini&&Topo->Mini);return M;
}
static void CloseCapture(MtkAudioCapture *M){
 C(MtkAudioCaptureQuiesce(M)==0&&!Wave->Registered&&!Topo->Registered&&!Linked);
 BoardClosed=true;C(MtkAudioCaptureClose(M)==0&&!LiveChannels);BoardClosed=false;
}
static size_t IndexOf(uint32_t Offset,uint32_t Value,size_t From=0){
 for(size_t I=From;I<AfeWrites.size();I++)if(AfeWrites[I].first==Offset&&AfeWrites[I].second==Value)return I;
 return SIZE_MAX;
}

int main(){
 RenderPort.Render=true;C(MtkWaveCyclicServiceAcquire(&RenderService,&RenderPort)==0);
 BaseGroups=LiveGroups;
 Reset();PmicReset();
 const LONG AdapterRefs=Adapter.Refs;const int ObjectsBefore=LiveObjects();

 // ---- open: marker, pin check, lease probe, registration ----
 auto M=OpenCapture();
 C(Last.Stage==MtkCaptureStageReady&&Last.Status==0&&!Last.Location&&!Marker&&CodecOpens==1&&CodecCloses==1);
 C((Names==std::vector<std::string>{"MtkTopologyMic","MtkWaveIn"}));
 C(Adapter.Refs>AdapterRefs&&MtkAudioCaptureActive(M));

 // ---- descriptors ----
 PPCFILTER_DESCRIPTOR D=nullptr;C(Wave->Mini->GetDescription(&D)==0&&D->PinCount==2&&D->NodeCount==1&&D->ConnectionCount==2);
 {
  auto Pins=D->Pins;auto &H=Pins[0].KsPinDescriptor;
  C(Pins[0].MaxGlobalInstanceCount==1&&H.DataFlow==KSPIN_DATAFLOW_OUT&&H.Communication==KSPIN_COMMUNICATION_SINK&&H.DataRangesCount==1);
  auto R=(const KSDATARANGE_AUDIO *)H.DataRanges[0];
  C(R->DataRange.FormatSize==sizeof(KSDATARANGE_AUDIO)&&R->MaximumChannels==2&&R->MinimumBitsPerSample==16&&
    R->MaximumBitsPerSample==16&&R->MinimumSampleFrequency==48000&&R->MaximumSampleFrequency==48000);
  C(Pins[1].KsPinDescriptor.DataFlow==KSPIN_DATAFLOW_IN&&Pins[1].KsPinDescriptor.Communication==KSPIN_COMMUNICATION_NONE);
  auto Links=(const PCCONNECTION_DESCRIPTOR *)D->Connections;
  C(Links[0].FromNode==PCFILTER_NODE&&Links[0].FromNodePin==1&&Links[0].ToNode==0&&Links[0].ToNodePin==1);
  C(Links[1].FromNode==0&&Links[1].FromNodePin==0&&Links[1].ToNode==PCFILTER_NODE&&Links[1].ToNodePin==0);
  const GUID Adc={0x4d837fe0,0xc555,0x11d0,{0x8a,0x2b,0,0xa0,0xc9,0x25,0x5a,0xc1}};
  C(!memcmp(((const PCNODE_DESCRIPTOR *)D->Nodes)->Type,&Adc,sizeof Adc));
  C(Wave->Mini->DataRangeIntersection(0,nullptr,nullptr,0,nullptr,nullptr)==STATUS_NOT_IMPLEMENTED);
 }
 C(Topo->Mini->GetDescription(&D)==0&&D->PinCount==2&&D->ConnectionCount==1);
 {
  const GUID Mic={0xdff21be1,0xf70f,0x11d0,{0xb9,0x17,0,0xa0,0xc9,0x22,0x31,0x96}};
  C(!memcmp(D->Pins[0].KsPinDescriptor.Category,&Mic,sizeof Mic)&&D->Pins[0].KsPinDescriptor.DataFlow==KSPIN_DATAFLOW_IN);
  C(D->Pins[1].KsPinDescriptor.DataFlow==KSPIN_DATAFLOW_OUT&&!D->Pins[1].AutomationTable);
  auto Link=(const PCCONNECTION_DESCRIPTOR *)D->Connections;
  C(Link->FromNode==PCFILTER_NODE&&Link->FromNodePin==0&&Link->ToNode==PCFILTER_NODE&&Link->ToNodePin==1);
  auto T=(const PCAUTOMATION_TABLE *)D->Pins[0].AutomationTable;C(T&&T->PropertyCount==1);
  ULONG Instance[2]={0,0};unsigned char Value[64];
  PCPROPERTY_REQUEST R={Topo->Mini,nullptr,PCFILTER_NODE,&T->Properties[0],1,8,Instance,0,Value,nullptr};
  C(T->Properties[0].Handler(&R)==STATUS_BUFFER_OVERFLOW&&R.ValueSize==36);
  R.ValueSize=35;C(T->Properties[0].Handler(&R)==STATUS_BUFFER_TOO_SMALL);
  R.ValueSize=64;C(T->Properties[0].Handler(&R)==0&&R.ValueSize==36);
  ULONG J[9];memcpy(J,Value,36);
  C(J[0]==36&&J[1]==1&&J[2]==4&&J[3]==0&&J[4]==0&&J[5]==14&&J[6]==1&&J[7]==1&&J[8]==1);
  R.Verb=0x200;R.ValueSize=64;C(T->Properties[0].Handler(&R)==0&&R.ValueSize==40);
  ULONG A;memcpy(&A,Value,4);C(A==0x201);
  R.ValueSize=4;C(T->Properties[0].Handler(&R)==0&&R.ValueSize==4);
  Instance[0]=1;R.Verb=1;R.ValueSize=64;C(T->Properties[0].Handler(&R)==STATUS_INVALID_PARAMETER);
  Instance[0]=0;R.Verb=2;C(T->Properties[0].Handler(&R)==STATUS_INVALID_DEVICE_REQUEST);
 }

 // ---- format admission ----
 {
  Pin P;Format F82=MakeFormat(82,2,48000),Mono=MakeFormat(104,1,48000),R44=MakeFormat(104,2,44100),B24=MakeFormat(104,2,48000,24);
  C(Wave->Mini->NewStream(&P.S,nullptr,0,0,FALSE,(PKSDATAFORMAT)F104.B,&P.D,&P.G)==STATUS_INVALID_PARAMETER);
  C(Wave->Mini->NewStream(&P.S,nullptr,0,1,TRUE,(PKSDATAFORMAT)F104.B,&P.D,&P.G)==STATUS_INVALID_PARAMETER);
  C(OpenPin(P,&Mono)==STATUS_NOT_SUPPORTED&&OpenPin(P,&R44)==STATUS_NOT_SUPPORTED&&OpenPin(P,&B24)==STATUS_NOT_SUPPORTED);
  C(!LiveChannels&&LiveGroups==BaseGroups);
  C(OpenPin(P,&F82)==0&&P.S->SetFormat((PKSDATAFORMAT)F104.B)==0&&P.S->SetFormat((PKSDATAFORMAT)R44.B)==STATUS_NOT_SUPPORTED);
  ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups); // the ring stays for the next stream
 }

 // ---- one stream: the stock order, ISR, position, pause/resume, stop ----
 {
  Pin P;C(OpenPin(P)==0&&LiveChannels==1&&LiveGroups==BaseGroups+1);
  ULONG Size=0;C(P.S->SetNotificationFreq(10,&Size)==10&&Size==1920);
  AfeWrites.clear();Sleeps.clear();
  C(Run(P)==0&&Running()&&RunMarks==1&&Marker==(0x100u|MtkCaptureStageRun));
  auto S=P.X();C(Handler.CaptureService==&S->Service&&S->Ring==192000&&S->Period==1920&&S->DmaBase==Physical);
  // VUL12 window, format, then memif, settle, IRQ13 count/rate/enable.
  C(Afe[0x37c]==Physical&&Afe[0x38c]==Physical+192000-1&&!Afe[0x378]&&!Afe[0x388]);
  C((Afe[0x374]&(0xfu<<24))==(10u<<24)&&(Afe[0x608]&0x3ffff)==480&&((Afe[0x2e8]>>20)&0xf)==10);
  size_t Base=IndexOf(0x37c,(uint32_t)Physical),Enable=IndexOf(0x1b04,0x80000000u),Count=IndexOf(0x608,480);
  size_t On=SIZE_MAX;for(size_t I=0;I<AfeWrites.size();I++)if(AfeWrites[I].first==0x3a0&&(AfeWrites[I].second&0x2000))On=I;
  C(Base!=SIZE_MAX&&Enable!=SIZE_MAX&&Count!=SIZE_MAX&&On!=SIZE_MAX&&Base<Enable&&Enable<Count&&Count<On);
  // Uplink (ADDA UL, 0xe40 etc.) precedes the VUL12 window.
  C(IndexOf(0xe40,0x30)<Base);
  bool Settled=false;for(auto U:Sleeps)Settled|=U==300;C(Settled);
  // IRQ13 reaches this stream's service through the real ISR.
  Afe[0x3a4]=0x2000;auto Before=Notifies;
  {std::lock_guard<std::mutex> L(IrqLock);IrqLocked=true;C(MtkAfeDl1Interrupt(nullptr,&Handler));IrqLocked=false;}
  C(Notifies==Before+1&&!Afe[0x3a4]&&!Handler.Faulted&&!RenderNotifies);
  // Position from VUL12_CUR at DISPATCH_LEVEL.
  Cursor=Physical+1920*3;ULONG Pos=0;Irql=2;C(P.S->GetPosition(&Pos)==0&&Pos==5760);Irql=0;
  // Pause: final position frozen, everything powered down, ISR detached.
  Cursor=Physical+4000;C(P.S->SetState(KSSTATE_PAUSE)==0&&PoweredDown()&&!Marker&&MarkEnds>=1);
  Cursor=Physical+9000;C(P.S->GetPosition(&Pos)==0&&Pos==4000);
  // Resume: the ring after the frozen offset reads as silence once.
  memset(S->Buffer.Cpu,0xaa,192000);
  C(P.S->SetState(KSSTATE_RUN)==0&&Running()&&RunMarks==1);
  auto Cpu=(const unsigned char *)S->Buffer.Cpu;C(Cpu[3999]==0xaa&&Cpu[4000]==0&&Cpu[191999]==0);
  Cursor=Physical+64;C(P.S->GetPosition(&Pos)==0&&Pos==64);
  C(P.S->SetState(KSSTATE_PAUSE)==0&&P.S->SetState(KSSTATE_STOP)==0&&P.S->GetPosition(&Pos)==0&&Pos==0&&PoweredDown());
  ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups&&!FreedBuffers);
 }

 // ---- 50 open -> run -> stop -> close -> open cycles on the one ring ----
 {
  const unsigned Opens=CodecOpens;
  for(unsigned N=0;N<50;N++){
   Pin P;C(OpenPin(P)==0&&P.D->BufferSize()==192000);ULONG Size=0;C(P.S->SetNotificationFreq(10,&Size)==10);
   auto Cpu=(unsigned char *)P.D->SystemAddress();C(!Cpu[0]&&!Cpu[191999]); // not the previous recording
   C(Run(P)==0&&Running());memset(Cpu,0x5a,192000);
   Cursor=Physical+16*(N+1);ULONG Pos=0;C(P.S->GetPosition(&Pos)==0&&Pos==16*(N+1));
   C(P.S->SetState(KSSTATE_PAUSE)==0&&P.S->SetState(KSSTATE_STOP)==0&&PoweredDown());
   P.D->SetBufferSize(96000);
   ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups);
  }
  C(CodecOpens==Opens+50&&CodecCloses==CodecOpens&&!FreedBuffers);
 }

 // ---- close during RUN: stopped, powered down, released, reopened ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  ClosePin(P);C(PoweredDown()&&LiveChannels==1&&LiveGroups==BaseGroups);
  Pin Q;C(OpenPin(Q)==0&&Run(Q)==0&&Running());ClosePin(Q);C(PoweredDown());
 }

 // ---- reopened before the old pin's destructor ran ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  {std::lock_guard<std::mutex> L(IrqLock);IrqLocked=true;Afe[0x3a4]=0x2000;C(MtkAfeDl1Interrupt(nullptr,&Handler));IrqLocked=false;}
  auto S=P.S;P.S=nullptr;S->Release();C(PoweredDown());
  Pin Q;C(OpenPin(Q)==0&&Q.D==P.D&&Q.G!=P.G&&LiveChannels==1&&Run(Q)==0&&Running());
  DestroyPin(P);C(Running()&&LiveChannels==1&&LiveGroups==BaseGroups+1&&Q.D->SystemAddress());
  ClosePin(Q);C(PoweredDown());
 }

 // ---- a lease the stop could not release: owed, then released by a later RUN ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  CodecCloseStatus=STATUS_IO_TIMEOUT;
  C(P.S->SetState(KSSTATE_PAUSE)==STATUS_IO_TIMEOUT&&Last.Stage==MtkCaptureStageStop&&CodecOpen&&!P.X()->Pinned);
  ClosePin(P);auto Tries=CodecTries;
  C(OpenPin(P)==0&&Run(P)==STATUS_IO_TIMEOUT&&CodecTries==Tries&&!Handler.CaptureService);
  C(Last.Stage==MtkCaptureStageCodec&&Last.Location==MtkCaptureCodecRunClose&&Last.Status==STATUS_IO_TIMEOUT);
  CodecCloseStatus=0;C(P.S->SetState(KSSTATE_RUN)==0&&Running()&&CodecTries==Tries+1);
  ClosePin(P);C(PoweredDown());
 }

 // ---- a second open is refused while one is open; races admit one ----
 {
  Pin P,Q;C(OpenPin(P)==0&&OpenPin(Q)==STATUS_DEVICE_BUSY&&!Q.S&&LiveChannels==1&&LiveGroups==BaseGroups+1);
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
  Cursor=Physical+2048;MtkAudioCaptureSuspend(M);C(PoweredDown());
  ULONG Pos=0;C(P.S->GetPosition(&Pos)==0&&Pos==2048);
  AccessStatus=STATUS_DEVICE_NOT_READY;auto Opens=CodecOpens;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY&&CodecOpens==Opens&&PoweredDown());
  AccessStatus=0;C(P.S->SetState(KSSTATE_RUN)==0&&Running());
  C(P.S->SetState(KSSTATE_PAUSE)==0&&PoweredDown());ClosePin(P);
 }

 // ---- start failures roll back to the stock off state ----
 {
  Pin P;C(OpenPin(P)==0);
  CodecOpenStatus=STATUS_NOT_SUPPORTED;
  C(Run(P)==STATUS_NOT_SUPPORTED&&Last.Stage==MtkCaptureStageCodec&&PoweredDown()&&!Marker);CodecOpenStatus=0;
  FailPmicAt=0x239A;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_IO_TIMEOUT&&Last.Stage==MtkCaptureStageUplink&&
    Last.Location==(MTK_CAPTURE_UPLINK_PMIC|0x239A)&&!CodecOpen);
  FailPmicAt=NoFault;
  for(unsigned A=0;A<0x8000;A++)C(A==0x23A0||Pmic[A]==PmicBase[A]);
  FailAfeWrite=0x37c;
  C(P.S->SetState(KSSTATE_RUN)!=0&&Last.Stage==MtkCaptureStageMemif&&PoweredDown());FailAfeWrite=NoFault;
  AgentStuck=1; // VUL12_ON never reads back
  C(P.S->SetState(KSSTATE_RUN)!=0&&Last.Stage==MtkCaptureStageMemif&&!Handler.CaptureService&&!CodecOpen);
  AgentStuck=0;FailAfeWrite=0x3a0; // IRQ13_MCU_ON
  C(P.S->SetState(KSSTATE_RUN)!=0&&Last.Stage==MtkCaptureStageMemif&&PoweredDown());FailAfeWrite=NoFault;
  // Platform not accessible: nothing is touched.
  AccessStatus=STATUS_DEVICE_NOT_READY;auto E=Executes,Opens=CodecOpens;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY&&Executes==E&&CodecOpens==Opens);AccessStatus=0;
  // Unsupported ring geometry from the channel.
  static_cast<Channel *>(P.D)->Size=1000;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_DATA_ERROR&&Last.Stage==MtkCaptureStageMemif&&!CodecOpen);
  static_cast<Channel *>(P.D)->Size=96000;ULONG Size=0;
  C(P.S->SetNotificationFreq(20,&Size)==20&&Size==3840&&Run(P)==0&&P.X()->Ring==96000&&(Afe[0x608]&0x3ffff)==960);
  C(P.S->SetState(KSSTATE_STOP)==0&&PoweredDown());
  ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups);
 }

 // ---- an IRQ that refuses the stop pins the stream until the board is gone ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  RefuseExecute=1;
  C(P.S->SetState(KSSTATE_PAUSE)!=0&&Last.Stage==MtkCaptureStageStop&&!CodecOpen&&P.X()->Pinned&&P.X()->Faulted);
  for(unsigned A=0;A<0x8000;A++)C(A==0x23A0||Pmic[A]==PmicBase[A]); // codec side powered down
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY);
  ClosePin(P);C(LiveChannels==1&&LiveGroups==BaseGroups+1); // DMA may still write the ring
  Pin Q;C(OpenPin(Q)==STATUS_DEVICE_BUSY);
  RefuseExecute=0;C(MtkAudioCaptureQuiesce(M)==0&&!FreedBuffers);
  BoardClosed=true;C(MtkAudioCaptureClose(M)==0);
  C(!LiveChannels&&LiveGroups==BaseGroups&&!Handler.CaptureService&&!LivePorts&&LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs);
 }

 // ---- release above PASSIVE_LEVEL is reaped by the next open ----
 Reset();M=OpenCapture();
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&P.S->SetState(KSSTATE_PAUSE)==0);
  auto S=P.S;P.S=nullptr;Irql=2;S->Release();Irql=0;P.D->Release();P.G->Release();
  C(LiveChannels==1);
  Pin Q;C(OpenPin(Q)==0&&LiveChannels==1&&Run(Q)==0);ClosePin(Q);C(LiveChannels==1);
 }
 CloseCapture(M);
 // ---- KS requests race the withdrawal: neither waits for the other ----
 for(unsigned N=0;N<20;N++){
  Reset();M=OpenCapture();Pin P;C(OpenPin(P)==0);
  std::atomic<bool> Stop{false},Started{false};
  std::thread Requests([&]{
   while(!Stop){
    std::lock_guard<std::recursive_mutex> L(DeviceMutex);
    (void)P.S->SetState(KSSTATE_RUN);(void)P.S->SetState(KSSTATE_PAUSE);Started=true;
   }
  });
  while(!Started)std::this_thread::yield();
  C(MtkAudioCaptureQuiesce(M)==0&&!Wave->Registered&&!Topo->Registered);
  Stop=true;Requests.join();C(PoweredDown());
  ClosePin(P);BoardClosed=true;C(MtkAudioCaptureClose(M)==0&&!LiveChannels);
 }
 Reset();M=OpenCapture();
 // ---- Quiesce during RUN: stopped, withdrawn, no new streams; Close frees ----
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  C(MtkAudioCaptureQuiesce(M)==0&&PoweredDown()&&!Wave->Registered&&!Topo->Registered&&!Linked);
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY);
  auto Mini=Wave->Mini;Mini->AddRef();Pin Q;
  C(Mini->NewStream(&Q.S,nullptr,0,0,TRUE,(PKSDATAFORMAT)F104.B,&Q.D,&Q.G)==STATUS_DEVICE_NOT_READY);
  BoardClosed=true;C(MtkAudioCaptureClose(M)==0&&LiveChannels==1); // the open pin's ring
  // PortCls still holds the pin and the miniport: both stay usable objects.
  ULONG Pos=1;C(P.S->GetPosition(&Pos)==0);
  C(Mini->NewStream(&Q.S,nullptr,0,0,TRUE,(PKSDATAFORMAT)F104.B,&Q.D,&Q.G)==STATUS_DEVICE_NOT_READY);
  ClosePin(P);Mini->Release();
  C(!LiveChannels&&LiveGroups==BaseGroups&&!LivePorts&&LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs);
 }

 // ---- surprise removal: no register access, codec still powered down ----
 Reset();M=OpenCapture();
 {
  Pin P;C(OpenPin(P)==0&&Run(P)==0&&Running());
  auto E=Executes;MtkAudioCaptureSeal(M);
  C(Executes==E&&!CodecOpen&&P.X()->Pinned);
  for(unsigned A=0;A<0x8000;A++)C(A==0x23A0||Pmic[A]==PmicBase[A]);
  ULONG Pos=0;C(P.S->GetPosition(&Pos)==0);
  ClosePin(P);C(LiveChannels==1&&MtkAudioCaptureQuiesce(M)==0);
  BoardClosed=true;C(MtkAudioCaptureClose(M)==0&&!LiveChannels&&!LivePorts);
  C(LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs);
 }

 // ---- PRM closed at startup: publish only, then check the codec on each RUN ----
 Reset();
 {
  Marker=0x122;CodecOpenStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  auto Tries=CodecTries;M=OpenCapture();
  C(Last.Stage==MtkCaptureStageReady&&!Last.Status&&Last.Location==MtkCaptureReadyPrmDeferred);
  C(Last.Value==(0x122u<<16)&&!Marker&&CodecTries==Tries+1&&PoweredDown());
  Pin P;C(OpenPin(P)==0&&CodecTries==Tries+1);
  C(Run(P)==STATUS_PRM_INTERFACE_INACCESSIBLE&&CodecTries==Tries+2);
  C(Last.Stage==MtkCaptureStageCodec&&Last.Location==MtkCaptureCodecRunOpen&&
    Last.Status==STATUS_PRM_INTERFACE_INACCESSIBLE&&!Marker&&PoweredDown()&&AfeWrites.empty());
  CodecOpenStatus=STATUS_NOT_SUPPORTED;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_NOT_SUPPORTED&&PoweredDown()&&!Marker&&AfeWrites.empty());
  CodecOpenStatus=0;
  C(P.S->SetState(KSSTATE_RUN)==0&&Running()&&Marker==0x127&&CodecTries==Tries+4);
  C(P.S->SetState(KSSTATE_STOP)==0&&PoweredDown()&&!Marker);
  ClosePin(P);CloseCapture(M);
 }
 // ---- open refusals: the speaker keeps going, nothing is published ----
 Reset();
 {
  MtkAudioCapture *N=nullptr;
  PinsStatus=STATUS_DEVICE_NOT_READY;Names.clear();
  C(MtkAudioCaptureOpen(&N,&Irp,&Adapter,&List,Platform())==STATUS_DEVICE_NOT_READY&&!N&&Names.empty());
  C(Last.Stage==MtkCaptureStagePins&&Last.Location==((ULONG(MtkCapturePinsMode)<<24)|(175u<<12)|0x350)&&!Marker);
  PinsStatus=0;CodecOpenStatus=STATUS_NOT_SUPPORTED;
  C(MtkAudioCaptureOpen(&N,&Irp,&Adapter,&List,Platform())==STATUS_NOT_SUPPORTED&&!N&&Names.empty());
  C(Last.Stage==MtkCaptureStageCodec&&Last.Location==MtkCaptureCodecProbeOpen&&!Marker);
  for(auto S:{STATUS_DEVICE_BUSY,STATUS_DEVICE_NOT_READY,STATUS_IO_TIMEOUT}){
   CodecOpenStatus=S;
   C(MtkAudioCaptureOpen(&N,&Irp,&Adapter,&List,Platform())==S&&!N&&Names.empty()&&!Marker);
  }
  CodecOpenStatus=0;CodecCloseStatus=STATUS_PRM_INTERFACE_INACCESSIBLE;
  C(MtkAudioCaptureOpen(&N,&Irp,&Adapter,&List,Platform())==CodecCloseStatus&&!N&&Names.empty());
  C(Last.Stage==MtkCaptureStageCodec&&Last.Location==MtkCaptureCodecProbeClose&&CodecOpen&&!Marker);
  C(ProbeCleanup==(MTK_CAPTURE_CODEC *)&CodecToken);
  const auto Tries=CodecTries;
  C(MtkAudioCaptureOpen(&N,&Irp,&Adapter,&List,Platform())==CodecCloseStatus&&!N&&ProbeCleanup&&CodecTries==Tries);
  CodecCloseStatus=0;C(MtkCaptureCodecReap(&ProbeCleanup)==0&&!ProbeCleanup&&!CodecOpen);
  for(int At=1;At<=2;At++){
   CodecOpenStatus=At==1?STATUS_PRM_INTERFACE_INACCESSIBLE:STATUS_SUCCESS;
   FailRegisterAt=At;FailRegister=STATUS_INSUFFICIENT_RESOURCES;Names.clear();
   C(MtkAudioCaptureOpen(&N,&Irp,&Adapter,&List,Platform())==STATUS_INSUFFICIENT_RESOURCES&&!N);
   C(Last.Stage==MtkCaptureStagePorts&&!Marker&&!LivePorts&&!Linked);
  }
  FailRegisterAt=0;
  C(MtkAudioCaptureOpen(nullptr,&Irp,&Adapter,&List,Platform())==STATUS_INVALID_PARAMETER);
  C(LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs);
 }
 // ---- a marker, however often this build was interrupted: recorded, the
 // open goes on and the Ready record names the marker ----
 Marker=0x127;
 {
  auto Count=Last.Count;PinsStatus=0;M=OpenCapture();
  C(Interrupted.Status==0&&Interrupted.Value==0x127&&Interrupted.Location==((ULONG(MtkAudioAttemptRetried)<<8)|3));
  C(Last.Count==Count+2&&Last.Stage==MtkCaptureStageReady&&Last.Status==0&&Last.Value==(0x127u<<16)&&!Marker);
  CloseCapture(M);
 }
 // ---- a stream left by a failed channel allocation reopens admission ----
 M=OpenCapture();
 {
  ChannelFailures=1;Pin P;C(OpenPin(P)==STATUS_INSUFFICIENT_RESOURCES&&!P.S&&!LiveChannels);
  C(OpenPin(P)==0);ClosePin(P);
  ChannelFailures=1;C(OpenPin(P)==0&&ChannelFailures==1);ClosePin(P); // no new contiguous memory needed
 }
 CloseCapture(M);
 // The published capture pin selects the confirmed input at RUN. A legacy
 // lease and an incorrect ACCDET reference cannot energize MICBIAS1.
 Reset();
 {
  MTK_AUDIO_CAPTURE_PLATFORM Routed=Platform();
  Routed.SelectInput=SelectInputFixture;Routed.WithJack=true;InputFixture=MtkCaptureInputHeadset;
  M=nullptr;
  C(MtkAudioCaptureOpen(&M,&Irp,&Adapter,&List,Routed)==STATUS_SUCCESS&&M);
  PPCFILTER_DESCRIPTOR Desc=nullptr;
  C(Topo->Mini->GetDescription(&Desc)==0&&Desc->AutomationTable);
  const auto Props=static_cast<const PCAUTOMATION_TABLE *>(Desc->AutomationTable);
  C(Props->PropertyCount==2);
  ULONG Jack[16]={},PinId=0;
  PCPROPERTY_REQUEST Read={};
  Read.MajorTarget=Topo->Mini;Read.PropertyItem=&Props->Properties[0];Read.Verb=1;
  Read.Instance=&PinId;Read.InstanceSize=sizeof(PinId);Read.Value=Jack;Read.ValueSize=sizeof(Jack);
  C(Read.PropertyItem->Handler(&Read)==0&&Jack[1]==2&&Jack[2]==4&&Jack[8]==1&&Jack[9]==4&&Jack[15]==0);
  MtkAudioCaptureJackConnected(M,true);
  C(Read.PropertyItem->Handler(&Read)==0&&Jack[8]==1&&Jack[15]==1);
  MtkAudioCaptureJackConnected(M,false);
  C(Read.PropertyItem->Handler(&Read)==0&&Jack[8]==1&&Jack[15]==0);
  Pin P;C(OpenPin(P)==STATUS_SUCCESS);
  C(Run(P)==STATUS_NOT_SUPPORTED&&PoweredDown());
  SharedCodecFixture=TRUE;Pmic[0x239c]=0x0014;Afe[0x124]=1;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_DEVICE_NOT_READY&&!CodecOpen);
  C(Pmic[0x239c]==0x0014&&Pmic[0x239a]==0&&!(Afe[0x1b00]&0x80000000u));
  Pmic[0x239c]=0x0064;
  C(P.S->SetState(KSSTATE_RUN)==STATUS_SUCCESS&&CodecOpen&&Handler.CaptureService);
  C(Pmic[0x2388]==0x5481&&Pmic[0x238a]==0x5481&&Pmic[0x239c]==0x0065&&Pmic[0x239a]==0);
  // A new route is picked at the next RUN. The stop matches the active
  // headset input and leaves the other direction's common ADDA gate on.
  InputFixture=MtkCaptureInputBuiltIn;
  C(P.S->SetState(KSSTATE_STOP)==STATUS_SUCCESS&&!CodecOpen&&!Handler.CaptureService);
  C(Pmic[0x239c]==0x0064&&Pmic[0x239a]==0&&(Afe[0x124]&1));
  C(Run(P)==STATUS_SUCCESS&&Running()&&Pmic[0x239c]==0x0064);
  C(P.S->SetState(KSSTATE_STOP)==STATUS_SUCCESS&&!CodecOpen);
  ClosePin(P);CloseCapture(M);
 }
 C(!LiveChannels&&LiveGroups==BaseGroups&&!LivePorts&&LiveObjects()==ObjectsBefore&&Adapter.Refs==AdapterRefs&&!MutexDepth);
 C(MtkWaveCyclicServiceClose(&RenderService,[](void *)->NTSTATUS{return 0;},nullptr)==0);
 C(!LiveGroups);
 printf("AudioCaptureTest passed (%u checks)\n",Checks.load());
 return 0;
}
