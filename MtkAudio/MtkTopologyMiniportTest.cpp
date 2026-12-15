// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MtkTopologyMiniport.h"
#include <cassert>
#include <atomic>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
static std::atomic<unsigned> Checks{0};static unsigned Irql,Alloc,Freed;static bool Fail;
#define C(X) do{++Checks;assert(X);}while(0)
unsigned char KeGetCurrentIrql(){return Irql;}
LONG InterlockedIncrement(volatile LONG *P){return __atomic_add_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedDecrement(volatile LONG *P){return __atomic_sub_fetch(P,1,__ATOMIC_SEQ_CST);}
static std::atomic<bool> CallEntered{false},CallContinue{false};
static void BlockCall(){CallEntered=true;while(!CallContinue.load())std::this_thread::yield();}
static void (*GateHook)();
LONG InterlockedCompareExchange(volatile LONG *P,LONG V,LONG C){__atomic_compare_exchange_n(P,&C,V,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);if(C==0&&V==1&&GateHook){auto H=GateHook;GateHook=nullptr;H();}return C;}
void *ExAllocatePool2(uint64_t,size_t N,ULONG){if(Fail)return nullptr;++Alloc;return calloc(1,N);}
void ExFreePoolWithTag(void *P,ULONG){++Freed;free(P);}
struct Parent:IUnknown {volatile LONG Refs=1;ULONG AddRef()override{return InterlockedIncrement(&Refs);}ULONG Release()override{return InterlockedDecrement(&Refs);}};
struct EventSink:IPortEvents {
 ULONG Refs=1,Adds=0,Signals=0;
 MtkTopologyMiniport *CloseDuringSignal=nullptr;
 ULONG AddRef()override{return ++Refs;}
 ULONG Release()override{return --Refs;}
 void AddEventToEventList(PKSEVENT_ENTRY E)override{C(E&&Refs==2);++Adds;}
 void GenerateEventList(GUID *Set,ULONG Id,BOOLEAN PinEvent,ULONG Pin,BOOLEAN NodeEvent,ULONG Node)override{
  C(Set&&Set->Data1==0xdd4f192e&&Id==1&&PinEvent&&Pin==1&&!NodeEvent&&Node==ULONG(-1)&&Refs==2);
  ++Signals;
  if(CloseDuringSignal)C(CloseDuringSignal->Close()==STATUS_DEVICE_NOT_READY);
 }
};
struct Port:IPortTopology {
 ULONG Refs=1;ULONG AddRef()override{return ++Refs;}ULONG Release()override{return --Refs;}
 EventSink Events;
 NTSTATUS Init(void *,void *,PUNKNOWN,PUNKNOWN,PRESOURCELIST)override{assert(false);return STATUS_NOT_SUPPORTED;}
 NTSTATUS QueryInterface(const GUID &Id,void **Out)override{
  if(Id.Data1!=0xa80f29c4)return STATUS_NOT_SUPPORTED;
  *Out=static_cast<IPortEvents *>(&Events);Events.AddRef();return STATUS_SUCCESS;
 }
};
static MtkTopologyMiniport *GateObject;
static void CloseDuringCall(){
 C(GateObject->Close()==STATUS_DEVICE_NOT_READY);
 PPCFILTER_DESCRIPTOR D=(PPCFILTER_DESCRIPTOR)1;C(GateObject->GetDescription(&D)==STATUS_DEVICE_NOT_READY&&D==(void*)1);
}
static void TestWiredJack(){
 Parent P;Port Port;MtkTopologyMiniport *M=nullptr;
 C(MtkTopologyMiniport::CreateWithJack(&P,&M)==0&&M);
 C(M->Init(&P,nullptr,&Port)==0&&Port.Events.Refs==2);
 PPCFILTER_DESCRIPTOR D=nullptr;
 C(M->GetDescription(&D)==0&&D->AutomationTable&&D->PinCount==2&&D->ConnectionCount==1);
 const auto A=static_cast<const PCAUTOMATION_TABLE *>(D->AutomationTable);
 C(A->PropertyCount==2&&A->EventCount==1);
 ULONG Pin=1,W[16]={};
 PCPROPERTY_REQUEST R={};
 R.MajorTarget=M;R.PropertyItem=&A->Properties[0];
 R.Verb=1;R.Instance=&Pin;R.InstanceSize=sizeof(Pin);
 C(R.PropertyItem->Handler(&R)==STATUS_BUFFER_OVERFLOW&&R.ValueSize==sizeof(W));
 R.Value=W;R.ValueSize=sizeof(W)-1;
 C(R.PropertyItem->Handler(&R)==STATUS_BUFFER_TOO_SMALL&&W[0]==0);
 R.ValueSize=sizeof(W);
 Pin=0;C(R.PropertyItem->Handler(&R)==STATUS_INVALID_PARAMETER);Pin=1;
 C(R.PropertyItem->Handler(&R)==0&&W[0]==sizeof(W)&&W[1]==2);
 C(W[2]==3&&W[7]==1&&W[8]==1&&W[9]==3&&W[11]==7&&W[14]==0&&W[15]==0);

 const auto E=static_cast<const PCEVENT_ITEM *>(A->Events);
 KSEVENT_ENTRY Entry;
 PCEVENT_REQUEST Event={};
 Event.MajorTarget=M;Event.EventItem=E;Event.EventEntry=&Entry;
 Event.Verb=PCEVENT_VERB_SUPPORT;C(E->Handler(&Event)==0);
 Event.Verb=PCEVENT_VERB_ADD;C(E->Handler(&Event)==0&&Port.Events.Adds==1);
 M->JackConnected(true);M->JackConnected(true);
 C(Port.Events.Signals==1&&R.PropertyItem->Handler(&R)==0&&W[8]==1&&W[15]==1);
 M->JackConnected(false);
 C(Port.Events.Signals==2&&R.PropertyItem->Handler(&R)==0&&W[8]==1&&W[15]==0);
 R.PropertyItem=&A->Properties[1];R.ValueSize=sizeof(W);
 C(R.PropertyItem->Handler(&R)==0&&R.ValueSize==24&&W[1]==2&&W[3]==0&&W[5]==1);
 Event.Verb=PCEVENT_VERB_REMOVE;C(E->Handler(&Event)==0);

 Port.Events.CloseDuringSignal=M;
 M->JackConnected(true);
 C(Port.Events.Signals==3&&Port.Events.Refs==2);
 C(M->Close()==0&&Port.Events.Refs==1);
 M->JackConnected(false);
 C(Port.Events.Signals==3&&R.PropertyItem->Handler(&R)==STATUS_DEVICE_NOT_READY);
 C(M->Release()==0&&P.Refs==1&&Alloc==Freed);
}
int main(){
 Parent P;Port Port;MtkTopologyMiniport *M=nullptr;
 C(MtkTopologyMiniport::Create(nullptr,&M)==STATUS_INVALID_PARAMETER&&!M);
 Fail=true;C(MtkTopologyMiniport::Create(&P,&M)==STATUS_INSUFFICIENT_RESOURCES&&!M&&P.Refs==1);Fail=false;
 C(MtkTopologyMiniport::Create(&P,&M)==0&&P.Refs==2);
 PPCFILTER_DESCRIPTOR D=nullptr;C(M->GetDescription(&D)==0&&D);
 C(D->Version==0&&!D->AutomationTable&&D->PinCount==2&&D->PinSize==sizeof(PCPIN_DESCRIPTOR));
 C(D->NodeCount==0&&!D->Nodes&&D->NodeSize==sizeof(PCNODE_DESCRIPTOR)&&D->ConnectionCount==1);
 const auto Conn=(const PCCONNECTION_DESCRIPTOR *)D->Connections;
 C(Conn->FromNode==PCFILTER_NODE&&Conn->FromNodePin==0&&Conn->ToNode==PCFILTER_NODE&&Conn->ToNodePin==1);
 C(D->CategoryCount==0&&!D->Categories);
 for(unsigned I=0;I<2;I++){
  const auto &Pin=D->Pins[I];const auto &K=Pin.KsPinDescriptor;
  C(!Pin.MaxGlobalInstanceCount&&!Pin.MaxFilterInstanceCount&&!Pin.MinFilterInstanceCount&&!Pin.AutomationTable);
  C(K.DataFlow==(I?KSPIN_DATAFLOW_OUT:KSPIN_DATAFLOW_IN)&&K.Communication==KSPIN_COMMUNICATION_NONE);
  C(K.Category&&K.Category->Data1==(I?0xdff21ce1u:0x6994ad04u)&&!K.Name);
  C(K.DataRangesCount==1&&K.DataRanges&&K.DataRanges[0]);
  auto R=K.DataRanges[0];C(R->FormatSize==64&&!R->Flags&&!R->SampleSize&&!R->Reserved);
  C(R->MajorFormat.Data1==0x73647561&&R->SubFormat.Data1==0x6dba3190&&R->Specifier.Data1==0x0f6417d6);
  ULONG N=77;KSDATARANGE Result={};
  C(M->DataRangeIntersection(I,R,R,0,nullptr,&N)==STATUS_BUFFER_OVERFLOW&&N==64);
  for(ULONG Size=1;Size<64;Size++){
   memset(&Result,0xa5,sizeof Result);auto Old=Result;N=77;
   C(M->DataRangeIntersection(I,R,R,Size,&Result,&N)==STATUS_BUFFER_TOO_SMALL&&N==77&&!memcmp(&Result,&Old,sizeof Result));
  }
  C(M->DataRangeIntersection(I,R,R,sizeof Result,&Result,&N)==0&&N==64&&!memcmp(&Result,R,64));
  for(unsigned Bad=0;Bad<7;Bad++){
   KSDATARANGE Input=*R;memset(&Result,0xa5,sizeof Result);auto Old=Result;N=77;
   if(Bad==0)Input.FormatSize++;
   if(Bad==1)Input.Flags=1;
   if(Bad==2)Input.SampleSize=4;
   if(Bad==3)Input.Reserved=1;
   if(Bad==4)Input.MajorFormat.Data1++;
   if(Bad==5)Input.SubFormat.Data1=1; // PCM is not a topology streaming format.
   if(Bad==6)Input.Specifier.Data1++;
   C(M->DataRangeIntersection(I,&Input,R,64,&Result,&N)==STATUS_NO_MATCH&&N==77&&!memcmp(&Result,&Old,64));
   C(M->DataRangeIntersection(I,R,&Input,64,&Result,&N)==STATUS_NO_MATCH&&N==77);
  }
  C(M->DataRangeIntersection(2,R,R,64,&Result,&N)==STATUS_INVALID_PARAMETER);
  C(M->DataRangeIntersection(I,R,R,64,nullptr,&N)==STATUS_INVALID_PARAMETER);
  C(M->DataRangeIntersection(I,R,R,64,&Result,nullptr)==STATUS_INVALID_PARAMETER);
  C(M->DataRangeIntersection(I,R,R,64,R,&N)==STATUS_INVALID_PARAMETER);
  C(M->DataRangeIntersection(I,R,R,64,&Result,(PULONG)&Result)==STATUS_INVALID_PARAMETER);
 }
 const GUID Ids[]={
 {0,0,0,{0xc0,0,0,0,0,0,0,0x46}},
 {0xb4c90a24,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}},
 {0xb4c90a31,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}}};
 for(auto Id:Ids){void *Q=nullptr;C(M->QueryInterface(Id,&Q)==0&&Q==static_cast<IMiniportTopology *>(M));C(M->Release()==1);}
 GUID Bad={1,0,0,{}};void *Q=(void *)1;C(M->QueryInterface(Bad,&Q)==STATUS_NOINTERFACE&&!Q);
 C(M->Init(nullptr,nullptr,&Port)==STATUS_INVALID_PARAMETER);
 C(M->Init(&P,nullptr,nullptr)==STATUS_INVALID_PARAMETER);
 C(M->Init(&P,nullptr,&Port)==0&&Port.Refs==1&&P.Refs==2);
 C(M->Init(&P,nullptr,&Port)==STATUS_INVALID_DEVICE_STATE);
 std::thread T([&]{for(unsigned I=0;I<40000;I++){M->AddRef();M->Release();}});
 for(unsigned I=0;I<40000;I++){M->AddRef();M->Release();}T.join();
 auto OldD=D;Irql=DISPATCH_LEVEL;C(M->GetDescription(&D)==STATUS_INVALID_PARAMETER&&D==OldD);
 C(M->Close()==STATUS_INVALID_PARAMETER);Irql=0;
 C(M->Close()==0&&M->Close()==0&&Port.Refs==1);
 C(M->GetDescription(&D)==STATUS_DEVICE_NOT_READY&&D==OldD);
 auto R=D->Pins[0].KsPinDescriptor.DataRanges[0];ULONG N=77;
 C(M->DataRangeIntersection(0,R,R,0,nullptr,&N)==STATUS_DEVICE_NOT_READY&&N==77);
 C(M->Init(&P,nullptr,&Port)==STATUS_INVALID_DEVICE_STATE);
 C(M->Release()==0&&P.Refs==1&&Alloc==Freed);
 C(MtkTopologyMiniport::Create(&P,&M)==0);C(M->Close()==0&&M->Init(&P,nullptr,&Port)==STATUS_INVALID_DEVICE_STATE);C(M->Release()==0&&P.Refs==1&&Alloc==Freed);
 C(MtkTopologyMiniport::Create(&P,&M)==0);GateObject=M;GateHook=CloseDuringCall;D=nullptr;
 C(M->GetDescription(&D)==0&&D&&P.Refs==2);C(M->Close()==0);
 C(M->Release()==0&&P.Refs==1&&Alloc==Freed);
 C(MtkTopologyMiniport::Create(&P,&M)==0);GateHook=BlockCall;PPCFILTER_DESCRIPTOR Racing=nullptr;
 std::thread Active([&]{C(M->GetDescription(&Racing)==0);});
 while(!CallEntered.load())std::this_thread::yield();
 C(M->Close()==STATUS_DEVICE_NOT_READY);PPCFILTER_DESCRIPTOR Rejected=(PPCFILTER_DESCRIPTOR)1;
 C(M->GetDescription(&Rejected)==STATUS_DEVICE_NOT_READY&&Rejected==(void*)1);
 CallContinue=true;Active.join();C(Racing&&P.Refs==2);C(M->Close()==0);
 C(M->Release()==0&&P.Refs==1&&Alloc==Freed);
 TestWiredJack();
 printf("MtkTopologyMiniport: %u checks and 80000 reference pairs, including shared jack notifications\n",Checks.load());
}
