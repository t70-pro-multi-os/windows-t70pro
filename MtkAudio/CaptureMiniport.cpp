// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CaptureMiniport.h"
extern "C" {
#include "AfeGeometry.h"
}
#include <stdint.h>
#include <string.h>
namespace {
constexpr ULONG StreamTag=0x53433743,MiniportTag=0x4d433743; // C7CS, C7CM
const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
const GUID MiniportId={0xb4c90a24,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID CyclicId={0xb4c90a27,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID StreamId={0xb4c90a28,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID AudioType={0x73647561,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
const GUID Pcm={1,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
const GUID WaveSpecifier={0x05589f81,0xc356,0x11ce,{0xbf,1,0,0xaa,0,0x55,0x59,0x5a}};
const GUID Analog={0x6dba3190,0x67bd,0x11cf,{0xa0,0xf7,0,0x20,0xaf,0xd1,0x56,0xe4}};
const GUID NoSpecifier={0x0f6417d6,0xc318,0x11d0,{0xa4,0x3f,0,0xa0,0xc9,0x22,0x31,0x96}};
const GUID AudioCategory={0x6994ad04,0x93ef,0x11d0,{0xa3,0xcc,0,0xa0,0xc9,0x22,0x31,0x96}};
const GUID AdcType={0x4d837fe0,0xc555,0x11d0,{0x8a,0x2b,0,0xa0,0xc9,0x25,0x5a,0xc1}};
constexpr LONG Closed=0x40000000,CountMask=0x3fffffff;
ULONG U16(const unsigned char *P){return ULONG(P[0])|ULONG(P[1])<<8;}
ULONG U32(const unsigned char *P){return U16(P)|U16(P+2)<<16;}
}

// ---- stream ----
MtkCaptureStream::MtkCaptureStream(MtkCaptureHost *H)
 :Host(H),Buffer{},Service{},DmaBase(0),Ring(0),Period(0),Interval(10),State(KSSTATE_STOP),
  Hardware(false),Pinned(false),Faulted(false),Released(0),Running(0),Frozen(0),Last(0),Refs(1){H->AddRef();}
NTSTATUS MtkCaptureStream::Create(MtkCaptureHost *H,MtkCaptureStream **Out){
 if(!H||!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 void *M=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(MtkCaptureStream),StreamTag);
 if(!M)return STATUS_INSUFFICIENT_RESOURCES;
 *Out=new(M) MtkCaptureStream(H);return STATUS_SUCCESS;
}
void MtkCaptureStream::Destroy(){
 auto H=Host;this->~MtkCaptureStream();ExFreePoolWithTag(this,StreamTag);H->Release();
}
void MtkCaptureStream::TakeRing(MTK_WAVECYCLIC_BUFFER *Kept){
 if(!Kept->Channel)return;
 Buffer=*Kept;*Kept={};
 Buffer.Channel->SetBufferSize(Buffer.Bytes); // PortCls may have shrunk it
 Silence(Buffer.Cpu,Buffer.Bytes);            // the previous recording
}
bool MtkCaptureStream::Plan(ULONG Ring,ULONG IntervalMs,ULONG *Period){
 if(!Period||!Ring||!IntervalMs||IntervalMs>1000)return false;
 const uint64_t Wanted=uint64_t(Rate)*IntervalMs/1000*FrameBytes;
 uint64_t Best=0,Distance=UINT64_MAX;
 for(ULONG K=2;K<=256;K++){
  if(Ring%K)continue;
  const ULONG Bytes=Ring/K;MTK_AFE_GEOMETRY G;
  // Any 16-byte aligned 32-bit base: the arithmetic limits do not depend on it.
  if(Bytes%16||!MtkAfeBufferGeometry(0x1000,Ring,Bytes,FrameBytes,&G))continue;
  const uint64_t D=Bytes>Wanted?Bytes-Wanted:Wanted-Bytes;
  if(D<Distance){Distance=D;Best=Bytes;}
 }
 if(!Best)return false;
 *Period=(ULONG)Best;return true;
}
bool MtkCaptureStream::FormatSupported(const KSDATAFORMAT *F){
 // KSDATAFORMAT_WAVEFORMATEX (PCM) or ..._WAVEFORMATEXTENSIBLE (PCM): 48 kHz,
 // two 16-bit channels, nothing else.
 if(!F||(F->FormatSize!=82&&F->FormatSize!=104)||F->Flags||(F->SampleSize&&F->SampleSize!=FrameBytes)||
    memcmp(&F->MajorFormat,&AudioType,sizeof(GUID))||memcmp(&F->SubFormat,&Pcm,sizeof(GUID))||
    memcmp(&F->Specifier,&WaveSpecifier,sizeof(GUID)))return false;
 const unsigned char *W=(const unsigned char *)F+64;
 const ULONG Tag=U16(W);
 if(U16(W+2)!=2||U32(W+4)!=Rate||U32(W+8)!=Rate*FrameBytes||U16(W+12)!=FrameBytes||U16(W+14)!=16)return false;
 if(F->FormatSize==82)return Tag==1;
 return Tag==0xfffe&&U16(W+16)>=22&&(U16(W+18)==16||U16(W+18)==0)&&(U32(W+20)==3||U32(W+20)==0)&&
  !memcmp(W+24,&Pcm,sizeof(GUID));
}
NTSTATUS MtkCaptureStream::QueryInterface(REFIID I,void **Out){
 if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
 if(memcmp(&I,&Unknown,sizeof I)&&memcmp(&I,&StreamId,sizeof I))return STATUS_NOINTERFACE;
 *Out=static_cast<IMiniportWaveCyclicStream *>(this);AddRef();return STATUS_SUCCESS;
}
ULONG MtkCaptureStream::AddRef(){return (ULONG)InterlockedIncrement(&Refs);}
ULONG MtkCaptureStream::Release(){
 LONG N=InterlockedDecrement(&Refs);
 // Pin closed: the host stops the hardware if needed, releases the service
 // group, takes the ring back, reopens admission and frees this object.
 if(!N)Host->Finished(this);
 return (ULONG)N;
}
NTSTATUS MtkCaptureStream::SetFormat(PKSDATAFORMAT F){
 if(!F||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 return FormatSupported(F)?STATUS_SUCCESS:STATUS_NOT_SUPPORTED;
}
ULONG MtkCaptureStream::SetNotificationFreq(ULONG IntervalMs,PULONG Size){
 if(!Size)return 0;*Size=0;
 if(!IntervalMs||KeGetCurrentIrql()!=PASSIVE_LEVEL)return 0;
 Host->Lock();
 ULONG Result=0;
 // Applies to the next RUN; a running period is not changed under the DMA.
 if(!Hardware&&Buffer.Channel){
  const ULONG N=Buffer.Channel->BufferSize();ULONG P=0;
  if(N&&N<=Buffer.Bytes&&Plan(N,IntervalMs,&P)){
   Interval=IntervalMs;Period=P;*Size=P;
   Result=(P+Rate*FrameBytes/1000-1)/(Rate*FrameBytes/1000);
  }
 }else if(Hardware&&Period){*Size=Period;Result=(Period+Rate*FrameBytes/1000-1)/(Rate*FrameBytes/1000);}
 Host->Unlock();return Result;
}
NTSTATUS MtkCaptureStream::SetState(KSSTATE New){
 if(KeGetCurrentIrql()!=PASSIVE_LEVEL||New<KSSTATE_STOP||New>KSSTATE_RUN)return STATUS_INVALID_PARAMETER;
 Host->Lock();
 NTSTATUS S=STATUS_SUCCESS;
 if(New==KSSTATE_RUN){
  if(Faulted)S=STATUS_DEVICE_NOT_READY;
  else if(!Hardware)S=Host->Start(this);
  if(S==STATUS_SUCCESS)State=New;
 }else{
  // Microphone and ADC are powered only while running (stock DAPM).
  if(Hardware){S=Host->Stop(this);if(S!=STATUS_SUCCESS)Faulted=true;}
  if(New==KSSTATE_STOP){InterlockedExchange(&Frozen,0);InterlockedExchange(&Last,0);}
  State=New;
 }
 Host->Unlock();return S;
}
NTSTATUS MtkCaptureStream::GetPosition(PULONG P){
 if(!P||KeGetCurrentIrql()>DISPATCH_LEVEL)return STATUS_INVALID_PARAMETER;
 if(!InterlockedCompareExchange(&Running,0,0)){*P=(ULONG)InterlockedCompareExchange(&Frozen,0,0);return STATUS_SUCCESS;}
 ULONG V=0;NTSTATUS S=Host->Position(this,&V);
 if(S==STATUS_SUCCESS){*P=V;return S;}
 // Stopped meanwhile: the stop recorded the final position.
 if(!InterlockedCompareExchange(&Running,0,0)){*P=(ULONG)InterlockedCompareExchange(&Frozen,0,0);return STATUS_SUCCESS;}
 return NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
}
NTSTATUS MtkCaptureStream::NormalizePhysicalPosition(PLONGLONG P){
 if(!P||*P<0)return STATUS_INVALID_PARAMETER;
 const uint64_t B=(uint64_t)*P,Den=uint64_t(Rate)*FrameBytes,Q=B/Den,R=B%Den;
 if(Q>((uint64_t)INT64_MAX-R*10000000/Den)/10000000)return STATUS_INVALID_PARAMETER;
 *P=(LONGLONG)(Q*10000000+R*10000000/Den);return STATUS_SUCCESS;
}
void MtkCaptureStream::Silence(void *P,ULONG N){
 const unsigned char Zero[32]={};
 while(P&&N){ULONG K=N>sizeof(Zero)?(ULONG)sizeof(Zero):N;RtlCopyDeviceMemory(P,Zero,K);P=(unsigned char *)P+K;N-=K;}
}

// ---- miniport ----
MtkCaptureMiniport::MtkCaptureMiniport(MtkCaptureHost *H)
 :Refs(1),Host(H),Port(nullptr),Initialized(false),Range{},RangePointer(&Range.DataRange),Bridge{},BridgePointer(&Bridge),
  Pins{},Adc{},Connections{},Filter{}{
 H->AddRef();
 Range.DataRange.FormatSize=sizeof Range;Range.DataRange.MajorFormat=AudioType;
 Range.DataRange.SubFormat=Pcm;Range.DataRange.Specifier=WaveSpecifier;
 Range.MaximumChannels=2;Range.MinimumBitsPerSample=Range.MaximumBitsPerSample=16;
 Range.MinimumSampleFrequency=Range.MaximumSampleFrequency=MtkCaptureStream::Rate;
 auto &Host0=Pins[0];
 Host0.MaxGlobalInstanceCount=Host0.MaxFilterInstanceCount=1;
 Host0.KsPinDescriptor.DataRangesCount=1;Host0.KsPinDescriptor.DataRanges=&RangePointer;
 Host0.KsPinDescriptor.DataFlow=KSPIN_DATAFLOW_OUT;Host0.KsPinDescriptor.Communication=KSPIN_COMMUNICATION_SINK;
 Host0.KsPinDescriptor.Category=&AudioCategory;
 Bridge.FormatSize=sizeof Bridge;Bridge.MajorFormat=AudioType;Bridge.SubFormat=Analog;Bridge.Specifier=NoSpecifier;
 auto &B=Pins[1].KsPinDescriptor;B.DataRangesCount=1;B.DataRanges=&BridgePointer;
 B.DataFlow=KSPIN_DATAFLOW_IN;B.Communication=KSPIN_COMMUNICATION_NONE;B.Category=&AudioCategory;
 // Bridge 1 -> ADC input (KSNODEPIN_STANDARD_IN 1); ADC output 0 -> host 0.
 Adc.Type=&AdcType;Connections[0]={PCFILTER_NODE,1,0,1};Connections[1]={0,0,PCFILTER_NODE,0};
 Filter.PinSize=sizeof Pins[0];Filter.PinCount=2;Filter.Pins=Pins;
 Filter.NodeSize=sizeof Adc;Filter.NodeCount=1;Filter.Nodes=&Adc;
 Filter.ConnectionCount=2;Filter.Connections=Connections;
}
NTSTATUS MtkCaptureMiniport::Create(MtkCaptureHost *H,MtkCaptureMiniport **Out){
 if(!H||!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 void *M=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(MtkCaptureMiniport),MiniportTag);
 if(!M)return STATUS_INSUFFICIENT_RESOURCES;
 *Out=new(M) MtkCaptureMiniport(H);return STATUS_SUCCESS;
}
bool MtkCaptureMiniport::Enter(){
 LONG V=InterlockedCompareExchange(&Calls,0,0);
 for(;;){
  if((V&Closed)||(V&CountMask)==CountMask)return false;
  LONG Old=InterlockedCompareExchange(&Calls,V+1,V);if(Old==V)return true;V=Old;
 }
}
void MtkCaptureMiniport::Leave(){InterlockedDecrement(&Calls);}
NTSTATUS MtkCaptureMiniport::Close(){
 if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 LONG V=InterlockedCompareExchange(&Calls,0,0);
 for(;;){LONG Old=InterlockedCompareExchange(&Calls,V|Closed,V);if(Old==V)break;V=Old;}
 if(InterlockedCompareExchange(&Calls,0,0)&CountMask)return STATUS_DEVICE_NOT_READY;
 Initialized=false;
 if(Port){auto P=Port;Port=nullptr;P->Release();}
 return STATUS_SUCCESS;
}
NTSTATUS MtkCaptureMiniport::QueryInterface(REFIID I,void **Out){
 if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
 if(memcmp(&I,&Unknown,sizeof I)&&memcmp(&I,&MiniportId,sizeof I)&&memcmp(&I,&CyclicId,sizeof I))return STATUS_NOINTERFACE;
 *Out=static_cast<IMiniportWaveCyclic *>(this);AddRef();return STATUS_SUCCESS;
}
ULONG MtkCaptureMiniport::AddRef(){return (ULONG)InterlockedIncrement(&Refs);}
ULONG MtkCaptureMiniport::Release(){
 LONG N=InterlockedDecrement(&Refs);
 if(!N){auto H=Host;auto P=Port;this->~MtkCaptureMiniport();ExFreePoolWithTag(this,MiniportTag);if(P)P->Release();H->Release();}
 return (ULONG)N;
}
NTSTATUS MtkCaptureMiniport::Init(PUNKNOWN Adapter,PRESOURCELIST Resources,PPORTWAVECYCLIC P){
 (void)Adapter;(void)Resources; // hardware belongs to the host
 if(!P||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 if(!Enter())return STATUS_INVALID_DEVICE_STATE;
 NTSTATUS S=STATUS_INVALID_DEVICE_STATE;
 if(!Initialized&&!Port){P->AddRef();Port=P;Initialized=true;S=STATUS_SUCCESS;}
 Leave();return S;
}
NTSTATUS MtkCaptureMiniport::GetDescription(PPCFILTER_DESCRIPTOR *Out){
 if(!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 if(!Enter())return STATUS_DEVICE_NOT_READY;
 NTSTATUS S=Initialized?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;if(!S)*Out=&Filter;
 Leave();return S;
}
NTSTATUS MtkCaptureMiniport::DataRangeIntersection(ULONG,PKSDATARANGE,PKSDATARANGE,ULONG,void *,PULONG){
 // One fixed PCM range per pin: the PortCls default intersection handler
 // produces exactly 48 kHz/16-bit/stereo for the host pin.
 return STATUS_NOT_IMPLEMENTED;
}
NTSTATUS MtkCaptureMiniport::NewStream(PMINIPORTWAVECYCLICSTREAM *Out,PUNKNOWN Outer,POOL_TYPE Pool,ULONG PinId,
 BOOLEAN Capture,PKSDATAFORMAT F,PDMACHANNEL *Dma,PSERVICEGROUP *Group){
 (void)Pool; // nonpaged by construction
 if(!Out||!Dma||!Group||!F||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 *Out=nullptr;*Dma=nullptr;*Group=nullptr;
 if(Outer||PinId!=0||!Capture)return STATUS_INVALID_PARAMETER;
 if(!MtkCaptureStream::FormatSupported(F))return STATUS_NOT_SUPPORTED;
 if(!Enter())return STATUS_DEVICE_NOT_READY;
 if(!Initialized||!Port){Leave();return STATUS_DEVICE_NOT_READY;}
 MtkCaptureStream *S=nullptr;NTSTATUS R=MtkCaptureStream::Create(Host,&S);
 if(R!=STATUS_SUCCESS){Leave();return R;}
 Host->Lock();
 R=Host->Admit(S);
 if(R==STATUS_SUCCESS&&!S->Buffer.Channel)
  R=MtkWaveCyclicBufferAcquire(&S->Buffer,Port,MtkCaptureStream::AllocationBytes,MtkCaptureStream::FrameBytes);
 if(R==STATUS_SUCCESS)R=MtkWaveCyclicServiceAcquire(&S->Service,Port);
 if(R==STATUS_SUCCESS&&!MtkCaptureStream::Plan(S->Buffer.Bytes,S->Interval,&S->Period))R=STATUS_DEVICE_DATA_ERROR;
 Host->Unlock();
 if(R!=STATUS_SUCCESS){
  // Never published: the release path gives back whatever was acquired
  // and, if it was admitted, reopens admission.
  S->Release();Leave();return NT_SUCCESS(R)?STATUS_DEVICE_NOT_READY:R;
 }
 S->Buffer.Channel->AddRef();S->Service.Group->AddRef();
 *Out=S;*Dma=S->Buffer.Channel;*Group=S->Service.Group;
 Leave();return STATUS_SUCCESS;
}
