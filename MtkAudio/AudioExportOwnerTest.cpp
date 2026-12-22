// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioExportOwner.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <atomic>
static unsigned Irql,Alloc,Freed,Fail;
unsigned char KeGetCurrentIrql(){return Irql;}
LONG InterlockedCompareExchange(volatile LONG *P,LONG V,LONG E){__atomic_compare_exchange_n(P,&E,V,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return E;}
LONG InterlockedIncrement(volatile LONG *P){return __atomic_add_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedDecrement(volatile LONG *P){return __atomic_sub_fetch(P,1,__ATOMIC_SEQ_CST);}
void *ExAllocatePool2(uint64_t,size_t N,ULONG){++Alloc;if(Alloc==Fail)return nullptr;return calloc(1,N);}
void ExFreePoolWithTag(void *P,ULONG){++Freed;free(P);}
#define REFS volatile LONG Refs=1;ULONG AddRef()override{return InterlockedIncrement(&Refs);}ULONG Release()override{return InterlockedDecrement(&Refs);}
struct Parent:IUnknown {REFS};
struct Stream:IMiniportWaveCyclicStream {REFS
 std::atomic<bool> Hold{false},Entered{false};
 unsigned Calls=0;
 NTSTATUS SetFormat(PKSDATAFORMAT F)override{assert(F);Calls++;return STATUS_NOT_SUPPORTED;}
 ULONG SetNotificationFreq(ULONG I,PULONG N)override{*N=I*4;Calls++;return I;}
 NTSTATUS SetState(KSSTATE S)override{assert(S==KSSTATE_PAUSE);Calls++;return 0;}
 NTSTATUS GetPosition(PULONG P)override{Entered=true;while(Hold)std::this_thread::yield();*P=16;Calls++;return 0;}
 NTSTATUS NormalizePhysicalPosition(PLONGLONG P)override{*P=123;Calls++;return 0;}
 void Silence(void *P,ULONG N)override{memset(P,0,N);Calls++;}
};
int main(){
 Parent P;Stream S;
 {
  MTK_AUDIO_EXPORT_OWNER O={};Alloc=Freed=0;Fail=1;PMINIPORTWAVECYCLICSTREAM OS=(PMINIPORTWAVECYCLICSTREAM)1;
  assert(MtkAudioExportWrap(&O,&P,&S,&OS)==STATUS_INSUFFICIENT_RESOURCES);
  assert(OS==(void *)1&&!O.Gate&&!Freed&&P.Refs==1&&S.Refs==1);
 }
 MTK_AUDIO_EXPORT_OWNER O={};Alloc=Freed=Fail=0;
 PMINIPORTWAVECYCLICSTREAM OS=nullptr;
 assert(MtkAudioExportRecycle(&O)==0&&MtkAudioExportWrap(&O,&P,&S,&OS)==0);
 assert(OS!=&S&&O.Gate==1&&P.Refs==2&&S.Refs==2&&MtkAudioExportRecycle(&O)==STATUS_DEVICE_BUSY);
 ULONG N=0;LONGLONG Position=0;KSDATAFORMAT F={};char Bytes[4]={1,2,3,4};
 assert(OS->SetFormat(&F)==STATUS_NOT_SUPPORTED&&OS->SetNotificationFreq(10,&N)==10&&N==40);
 assert(OS->SetState(KSSTATE_PAUSE)==0&&OS->GetPosition(&N)==0&&N==16);
 assert(OS->NormalizePhysicalPosition(&Position)==0&&Position==123);OS->Silence(Bytes,4);assert(!Bytes[0]&&S.Calls==6);
 const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
 void *Q=nullptr;assert(OS->QueryInterface(Unknown,&Q)==0&&Q==OS);((IUnknown *)Q)->Release();
 // PortCls probes for interfaces this stream does not have.
 GUID Bad={1,0,0,{}};Q=(void *)1;assert(OS->QueryInterface(Bad,&Q)==STATUS_NOINTERFACE&&!Q);
 std::thread T([&]{for(unsigned I=0;I<40000;I++){OS->AddRef();OS->Release();}});
 for(unsigned I=0;I<40000;I++){OS->AddRef();OS->Release();}
 T.join();
 // The final Release (pin close) is what lets the next stream in.
 assert(OS->Release()==0&&!O.Gate&&P.Refs==1&&S.Refs==1&&MtkAudioExportRecycle(&O)==0);
 assert(MtkAudioExportWrap(&O,&P,&S,&OS)==0);
 assert(MtkAudioExportDrain(&O)==STATUS_DEVICE_NOT_READY);
 auto Before=Alloc;PMINIPORTWAVECYCLICSTREAM Other=nullptr;
 assert(MtkAudioExportWrap(&O,&P,&S,&Other)==STATUS_DEVICE_NOT_READY&&Alloc==Before&&MtkAudioExportRecycle(&O)==STATUS_DEVICE_NOT_READY);
 assert(OS->Release()==0);
 assert(MtkAudioExportDrain(&O)==0&&Freed==Alloc&&P.Refs==1&&S.Refs==1);
 assert(MtkAudioExportDrain(&O)==0);
 MTK_AUDIO_EXPORT_OWNER Empty={};assert(MtkAudioExportDrain(&Empty)==0);
 assert(MtkAudioExportWrap(&Empty,&P,&S,&Other)==STATUS_DEVICE_NOT_READY);
 assert(MtkAudioExportWrap(nullptr,&P,&S,&Other)==STATUS_INVALID_PARAMETER);
 MTK_AUDIO_EXPORT_OWNER Invalid={};
 assert(MtkAudioExportWrap(&Invalid,&P,&S,(PMINIPORTWAVECYCLICSTREAM *)&Invalid)==STATUS_INVALID_PARAMETER);
 Irql=DISPATCH_LEVEL;assert(MtkAudioExportDrain(&Invalid)==STATUS_INVALID_PARAMETER);Irql=0;
 for(unsigned Race=0;Race<200;Race++){
  MTK_AUDIO_EXPORT_OWNER Racing={};PMINIPORTWAVECYCLICSTREAM RS=nullptr;
  assert(MtkAudioExportWrap(&Racing,&P,&S,&RS)==0);
  std::atomic<bool> Go{false};
  std::thread Releaser([&]{while(!Go.load(std::memory_order_acquire)){}RS->Release();});
  Go.store(true,std::memory_order_release);
  auto Status=MtkAudioExportDrain(&Racing);assert(Status==0||Status==STATUS_DEVICE_NOT_READY);
  Releaser.join();assert(MtkAudioExportDrain(&Racing)==0&&P.Refs==1&&S.Refs==1);
 }
 // Quiesce reports busy until admitted calls finish. COM references stay live.
 {
  MTK_AUDIO_EXPORT_OWNER Work={};PMINIPORTWAVECYCLICSTREAM WS=nullptr;
  assert(MtkAudioExportWrap(&Work,&P,&S,&WS)==0);
  Work.WorkGate=0x3fffffff;ULONG Sentinel=42;
  assert(WS->GetPosition(&Sentinel)==STATUS_DEVICE_NOT_READY&&Sentinel==42);
  Work.WorkGate=0;
  S.Hold=true;S.Entered=false;ULONG At=0;
  std::thread Call([&]{assert(WS->GetPosition(&At)==0&&At==16);});
  while(!S.Entered)std::this_thread::yield();
  assert(MtkAudioExportQuiesce(&Work)==STATUS_DEVICE_NOT_READY);
  ULONG Output=0x1234;LONGLONG Wide=0x1234;
  assert(WS->GetPosition(&Output)==STATUS_DEVICE_NOT_READY&&Output==0x1234);
  assert(WS->SetFormat(&F)==STATUS_DEVICE_NOT_READY&&WS->SetState(KSSTATE_PAUSE)==STATUS_DEVICE_NOT_READY);
  assert(WS->SetNotificationFreq(10,&Output)==0&&Output==0x1234);
  assert(WS->NormalizePhysicalPosition(&Wide)==STATUS_DEVICE_NOT_READY&&Wide==0x1234);
  char Data[]={1,2,3,4};WS->Silence(Data,4);assert(Data[0]==1);
  assert(MtkAudioExportWrap(&Work,&P,&S,&Other)==STATUS_DEVICE_NOT_READY);
  S.Hold=false;Call.join();assert(MtkAudioExportQuiesce(&Work)==0);
  assert(MtkAudioExportDrain(&Work)==STATUS_DEVICE_NOT_READY);
  assert(WS->QueryInterface(Unknown,&Q)==0);((IUnknown*)Q)->Release();
  WS->Release();assert(MtkAudioExportDrain(&Work)==0&&P.Refs==1);
 }
 {
  MTK_AUDIO_EXPORT_OWNER Work={};assert(MtkAudioExportQuiesce(&Work)==0);
  assert(MtkAudioExportQuiesce(&Work)==0&&MtkAudioExportDrain(&Work)==0);
  assert(MtkAudioExportQuiesce(nullptr)==STATUS_INVALID_PARAMETER);
  Irql=DISPATCH_LEVEL;assert(MtkAudioExportQuiesce(&Work)==STATUS_INVALID_PARAMETER);Irql=0;
 }
 puts("Audio stream export allocation, reference lifetime and rundown passed");
 return 0;
}
