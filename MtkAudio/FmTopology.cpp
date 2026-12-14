// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FmTopology.h"
#include <ksmedia.h>
#include <stdint.h>
#include <string.h>
namespace {
constexpr ULONG Tag=0x46543743; // C7TF
const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
const GUID MiniportId={0xb4c90a24,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID TopologyId={0xb4c90a31,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID AudioType={0x73647561,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
const GUID Analog={0x6dba3190,0x67bd,0x11cf,{0xa0,0xf7,0,0x20,0xaf,0xd1,0x56,0xe4}};
const GUID NoSpecifier={0x0f6417d6,0xc318,0x11d0,{0xa4,0x3f,0,0xa0,0xc9,0x22,0x31,0x96}};
const GUID AudioCategory={0x6994ad04,0x93ef,0x11d0,{0xa3,0xcc,0,0xa0,0xc9,0x22,0x31,0x96}};
// KSNODETYPE_FM_RX and the pin name looked up under MediaCategories.
const GUID FmRx={0x834a733c,0xf485,0x41c0,{0xa6,0x2b,0x51,0x30,0x25,0x01,0x4e,0x40}};
const GUID FmName={0x046238f9,0x955c,0x4fec,{0xaa,0xd6,0x4e,0x64,0x75,0xa4,0x9b,0xa7}};
const GUID JackSet={0x4509f757,0x2d46,0x4637,{0x8e,0x62,0xce,0x7d,0xb9,0x44,0xf5,0x7b}};
const GUID General={0x97e99ba0,0xbdea,0x11cf,{0xa5,0xd6,0x28,0xdb,4,0xc1,0,0}};
constexpr ULONG Get=1,Basic=0x200,JackDescription=1;
const PCPROPERTY_ITEM Property={&JackSet,JackDescription,Get|Basic,MtkFmTopologyMiniport::JackProperty};
const PCAUTOMATION_TABLE Automation={sizeof Property,1,&Property,0,0,nullptr,0,0,nullptr,0};
// KSMULTIPLE_ITEM followed by one KSJACK_DESCRIPTION.
struct Jack {
 ULONG Size,Count;
 ULONG ChannelMapping,Color,ConnectionType,GeoLocation,GenLocation,PortConnection,IsConnected;
};
static_assert(sizeof(Jack)==36,"jack wire layout");
// KSPROPERTY_DESCRIPTION without members.
struct Support {ULONG Access,Size;GUID Type;ULONG TypeId,TypeFlags,Lists,Reserved;};
static_assert(sizeof(Support)==40,"KS support wire layout");
#ifdef _NTDDK_
static_assert(sizeof(KSMULTIPLE_ITEM)==8&&sizeof(KSJACK_DESCRIPTION)==28,"KS jack layout");
static_assert(sizeof(KSPROPERTY_DESCRIPTION)==40,"KS description layout");
static_assert(KSPROPERTY_JACK_DESCRIPTION==JackDescription&&KSPROPERTY_TYPE_GET==Get&&KSPROPERTY_TYPE_BASICSUPPORT==Basic,"KS identifiers");
static_assert(KSAUDIO_SPEAKER_STEREO==3&&eConnTypeUnknown==0&&eGeoLocNotApplicable==14&&
              eGenLocInternal==1&&ePortConnIntegratedDevice==1,"jack enumerations");
#endif
// The receiver inside the combo chip: stereo, internal, integrated, always
// present; no geometric location.
constexpr Jack Value={sizeof(Jack),1,3,0,0,14,1,1,1};
bool Overlap(const void *A,size_t N,const void *B,size_t M){
 uintptr_t X=(uintptr_t)A,Y=(uintptr_t)B;
 return N>UINTPTR_MAX-X||M>UINTPTR_MAX-Y||(N&&M&&X<Y+M&&Y<X+N);
}
}
MtkFmTopologyMiniport::MtkFmTopologyMiniport(PUNKNOWN P)
 :Refs(1),Parent(P),Closed(0),Initialized(false),BridgeRange{},RangePointer(&BridgeRange),Pins{},Connection{},Filter{}{
 BridgeRange.FormatSize=sizeof BridgeRange;BridgeRange.MajorFormat=AudioType;
 BridgeRange.SubFormat=Analog;BridgeRange.Specifier=NoSpecifier;
 for(unsigned I=0;I<2;I++){
  auto &K=Pins[I].KsPinDescriptor;K.DataRangesCount=1;K.DataRanges=&RangePointer;
  K.DataFlow=I?KSPIN_DATAFLOW_OUT:KSPIN_DATAFLOW_IN;
  K.Communication=KSPIN_COMMUNICATION_NONE;K.Category=I?&AudioCategory:&FmRx;
 }
 Pins[0].AutomationTable=&Automation;Pins[0].KsPinDescriptor.Name=&FmName;
 Connection={PCFILTER_NODE,0,PCFILTER_NODE,1};
 Filter.PinSize=sizeof Pins[0];Filter.PinCount=2;Filter.Pins=Pins;
 Filter.NodeSize=sizeof(PCNODE_DESCRIPTOR);Filter.ConnectionCount=1;Filter.Connections=&Connection;
}
NTSTATUS MtkFmTopologyMiniport::Create(PUNKNOWN P,MtkFmTopologyMiniport **Out){
 if(!P||!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 void *M=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(MtkFmTopologyMiniport),Tag);
 if(!M)return STATUS_INSUFFICIENT_RESOURCES;
 P->AddRef();*Out=new(M) MtkFmTopologyMiniport(P);return STATUS_SUCCESS;
}
NTSTATUS MtkFmTopologyMiniport::QueryInterface(REFIID I,void **Out){
 if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
 if(memcmp(&I,&Unknown,sizeof I)&&memcmp(&I,&MiniportId,sizeof I)&&memcmp(&I,&TopologyId,sizeof I))return STATUS_NOINTERFACE;
 *Out=static_cast<IMiniportTopology *>(this);AddRef();return STATUS_SUCCESS;
}
ULONG MtkFmTopologyMiniport::AddRef(){return (ULONG)InterlockedIncrement(&Refs);}
ULONG MtkFmTopologyMiniport::Release(){
 LONG N=InterlockedDecrement(&Refs);
 if(!N){auto P=Parent;this->~MtkFmTopologyMiniport();ExFreePoolWithTag(this,Tag);P->Release();}
 return (ULONG)N;
}
NTSTATUS MtkFmTopologyMiniport::Init(PUNKNOWN Adapter,PRESOURCELIST Resources,PPORTTOPOLOGY Port){
 (void)Resources;
 if(!Adapter||!Port||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 if(Initialized||InterlockedCompareExchange(&Closed,0,0))return STATUS_INVALID_DEVICE_STATE;
 Initialized=true;return STATUS_SUCCESS;
}
NTSTATUS MtkFmTopologyMiniport::Close(){
 if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 InterlockedExchange(&Closed,1);return STATUS_SUCCESS;
}
NTSTATUS MtkFmTopologyMiniport::GetDescription(PPCFILTER_DESCRIPTOR *Out){
 if(!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 if(!Initialized||InterlockedCompareExchange(&Closed,0,0))return STATUS_DEVICE_NOT_READY;
 *Out=&Filter;return STATUS_SUCCESS;
}
NTSTATUS MtkFmTopologyMiniport::DataRangeIntersection(ULONG Pin,PKSDATARANGE Client,
 PKSDATARANGE Matching,ULONG Capacity,void *Output,PULONG Length){
 if(Pin>1||!Client||!Matching||!Length||(!Output&&Capacity)||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 if(InterlockedCompareExchange(&Closed,0,0))return STATUS_DEVICE_NOT_READY;
 if(Client->FormatSize!=sizeof BridgeRange||Matching->FormatSize!=sizeof BridgeRange||
    memcmp(Client,&BridgeRange,sizeof BridgeRange)||memcmp(Matching,&BridgeRange,sizeof BridgeRange))return STATUS_NO_MATCH;
 if(Overlap(Output,Capacity?sizeof BridgeRange:0,this,sizeof(*this))||
    Overlap(Output,Capacity?sizeof BridgeRange:0,Client,sizeof BridgeRange))return STATUS_INVALID_PARAMETER;
 if(!Capacity){*Length=sizeof BridgeRange;return STATUS_BUFFER_OVERFLOW;}
 if(Capacity<sizeof BridgeRange)return STATUS_BUFFER_TOO_SMALL;
 memcpy(Output,&BridgeRange,sizeof BridgeRange);*Length=sizeof BridgeRange;return STATUS_SUCCESS;
}
NTSTATUS MtkFmTopologyMiniport::JackProperty(PPCPROPERTY_REQUEST R){
 if(!R||!R->MajorTarget||!R->PropertyItem||!R->PropertyItem->Set||
    memcmp(R->PropertyItem->Set,&JackSet,sizeof JackSet)||R->PropertyItem->Id!=JackDescription||
    KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 // KSP_PIN: the pin id follows the KSPROPERTY header.
 if(R->InstanceSize<sizeof(ULONG)||!R->Instance)return STATUS_INVALID_PARAMETER;
 ULONG PinId;memcpy(&PinId,R->Instance,sizeof PinId);
 if(PinId!=0)return STATUS_INVALID_PARAMETER;
 const ULONG Verb=R->Verb&~ULONG(0x10000000); // KSPROPERTY_TYPE_TOPOLOGY routing modifier
 if(Verb==Get){
  if(!R->ValueSize){R->ValueSize=sizeof(Jack);return STATUS_BUFFER_OVERFLOW;}
  if(R->ValueSize<sizeof(Jack))return STATUS_BUFFER_TOO_SMALL;
  if(!R->Value||Overlap(R->Value,sizeof(Jack),R,sizeof(*R)))return STATUS_INVALID_PARAMETER;
  memcpy(R->Value,&Value,sizeof Value);R->ValueSize=sizeof(Jack);return STATUS_SUCCESS;
 }
 if(Verb==Basic){
  if(!R->ValueSize){R->ValueSize=sizeof(Support);return STATUS_BUFFER_OVERFLOW;}
  if(R->ValueSize<sizeof(ULONG))return STATUS_BUFFER_TOO_SMALL;
  if(!R->Value||Overlap(R->Value,R->ValueSize<sizeof(Support)?sizeof(ULONG):sizeof(Support),R,sizeof(*R)))
   return STATUS_INVALID_PARAMETER;
  const ULONG Access=Get|Basic;
  if(R->ValueSize<sizeof(Support)){memcpy(R->Value,&Access,sizeof Access);R->ValueSize=sizeof(ULONG);return STATUS_SUCCESS;}
  Support S={Access,sizeof(Support),General,0xffff /* VT_ILLEGAL */,0,0,0};
  memcpy(R->Value,&S,sizeof S);R->ValueSize=sizeof(Support);return STATUS_SUCCESS;
 }
 return STATUS_INVALID_DEVICE_REQUEST;
}
