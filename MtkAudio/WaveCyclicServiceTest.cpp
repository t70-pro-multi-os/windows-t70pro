// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WaveCyclicService.h"
#include <cassert>
#include <atomic>
#include <thread>
#include <cstdio>
static unsigned Irql;
static NTSTATUS CreateStatus,ProofStatus;static bool NullGroup;static unsigned Proofs;
unsigned char KeGetCurrentIrql(){return (unsigned char)Irql;}
LONG InterlockedCompareExchange(volatile LONG *P,LONG N,LONG V){__atomic_compare_exchange_n(P,&V,N,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return V;}
LONG InterlockedDecrement(volatile LONG *P){return __atomic_sub_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedIncrement(volatile LONG *P){return __atomic_add_fetch(P,1,__ATOMIC_SEQ_CST);}
// portcls.sys: Notify only queues the group's DPC, which locks the group. The
// destructor removes a queued DPC without waiting for one another CPU already
// runs, so every Notify leaves such a DPC until KeFlushQueuedDpcs returns.
static std::atomic<bool> DpcRunning{false};static bool Detached;
void KeFlushQueuedDpcs(){assert(!Irql&&Detached);Detached=false;DpcRunning=false;}
struct Group:IServiceGroup {unsigned Refs=0;ULONG AddRef()override{return ++Refs;}ULONG Release()override{assert(Refs&&(Refs>1||!DpcRunning));return --Refs;}};static Group G;
NTSTATUS PcNewServiceGroup(PSERVICEGROUP *Out,PUNKNOWN O){assert(!O);if(CreateStatus)return CreateStatus;if(!NullGroup){G.Refs=1;*Out=&G;}return 0;}
static NTSTATUS Proof(void *){++Proofs;Detached=!ProofStatus;return ProofStatus;}
struct Port:IPortWaveCyclic {
 unsigned Refs=1;std::atomic<unsigned> Calls{0};std::atomic<bool> Hold{false},Entered{false};
 ULONG AddRef()override{return ++Refs;}ULONG Release()override{assert(Refs>1);return --Refs;}
 NTSTATUS Init(void *,void *,PUNKNOWN,PUNKNOWN,PRESOURCELIST)override{assert(false);return -1;}
 NTSTATUS NewMasterDmaChannel(IDmaChannel **,PUNKNOWN,PRESOURCELIST,ULONG,BOOLEAN,BOOLEAN,DMA_WIDTH,DMA_SPEED)override{assert(false);return -1;}
 void Notify(IServiceGroup *Group)override{assert(Group==&G&&Refs==2&&G.Refs==1);++Calls;DpcRunning=true;Entered=true;while(Hold)std::this_thread::yield();}
};
int main(){
 for(unsigned T=0;T<3;T++){
  Port P;MTK_WAVECYCLIC_SERVICE O={};CreateStatus=T==0?STATUS_NOT_SUPPORTED:T==1?0x103:0;NullGroup=T==2;
  assert(MtkWaveCyclicServiceAcquire(&O,&P)!=0&&P.Refs==1&&!G.Refs);
  assert(MtkWaveCyclicServiceClose(&O,Proof,nullptr)==0);
 }
 CreateStatus=0;NullGroup=false;Port P;MTK_WAVECYCLIC_SERVICE O={};
 assert(MtkWaveCyclicServiceAcquire(&O,&P)==0&&P.Refs==2&&G.Refs==1);
 O.Gate=0x1fffffff;assert(!MtkWaveCyclicServiceNotifyConfirmed(&O)&&!P.Calls);O.Gate=0;
 Irql=DISPATCH_LEVEL;assert(MtkWaveCyclicServiceClose(&O,Proof,nullptr)==STATUS_INVALID_PARAMETER&&!O.Gate);Irql=0;
 assert(MtkWaveCyclicServiceNotifyConfirmed(&O)&&P.Calls==1&&O.Submitted==1&&!O.Suppressed);
 P.Hold=true;P.Entered=false;std::thread Worker([&]{assert(MtkWaveCyclicServiceNotifyConfirmed(&O));});
 while(!P.Entered)std::this_thread::yield();
 assert(MtkWaveCyclicServiceClose(&O,Proof,nullptr)==STATUS_DEVICE_NOT_READY&&!Proofs&&P.Refs==2);
 assert(!MtkWaveCyclicServiceNotifyConfirmed(&O));P.Hold=false;Worker.join();
 assert(MtkWaveCyclicServiceClose(&O,nullptr,nullptr)==STATUS_DEVICE_NOT_READY&&P.Refs==2);
 ProofStatus=0x103;assert(MtkWaveCyclicServiceClose(&O,Proof,nullptr)==STATUS_DEVICE_NOT_READY&&P.Refs==2);
 ProofStatus=STATUS_NOT_SUPPORTED;assert(MtkWaveCyclicServiceClose(&O,Proof,nullptr)==ProofStatus&&G.Refs==1);
 ProofStatus=0;assert(MtkWaveCyclicServiceClose(&O,Proof,nullptr)==0&&P.Refs==1&&!G.Refs);
 assert(!MtkWaveCyclicServiceNotifyConfirmed(&O)&&P.Calls==2);
 auto Count=Proofs;assert(MtkWaveCyclicServiceClose(&O,Proof,nullptr)==0&&Proofs==Count);
 assert(MtkWaveCyclicServiceAcquire(&O,&P)!=0);
 // A temporary pause is not Close, including a pause that initially finds an
 // already-entered Notify. New submissions are suppressed, not reported failed.
 MTK_WAVECYCLIC_SERVICE Empty={};
 assert(MtkWaveCyclicServicePause(nullptr)==STATUS_INVALID_PARAMETER);
 assert(MtkWaveCyclicServiceResume(nullptr)==STATUS_INVALID_PARAMETER);
 assert(MtkWaveCyclicServicePause(&Empty)==STATUS_DEVICE_NOT_READY);
 assert(MtkWaveCyclicServiceResume(&Empty)==STATUS_DEVICE_NOT_READY);
 for(unsigned Round=0;Round<100;Round++){
  Port Q;MTK_WAVECYCLIC_SERVICE S={};assert(MtkWaveCyclicServiceAcquire(&S,&Q)==0);
  Irql=DISPATCH_LEVEL;
  assert(MtkWaveCyclicServicePause(&S)==STATUS_INVALID_PARAMETER&&!S.Gate);
  assert(MtkWaveCyclicServiceResume(&S)==STATUS_INVALID_PARAMETER&&!S.Gate);Irql=0;
  assert(MtkWaveCyclicServiceResume(&S)==0);
  Q.Hold=true;std::thread N([&]{assert(MtkWaveCyclicServiceNotifyConfirmed(&S));});
  while(!Q.Entered)std::this_thread::yield();
  assert(MtkWaveCyclicServicePause(&S)==STATUS_DEVICE_NOT_READY);
  assert(MtkWaveCyclicServiceNotifyConfirmed(&S)&&Q.Calls==1);
  assert(MtkWaveCyclicServiceResume(&S)==STATUS_DEVICE_NOT_READY);
  Q.Hold=false;N.join();
  assert(MtkWaveCyclicServicePause(&S)==0);
  auto Submitted=S.Submitted,Suppressed=S.Suppressed;
  for(unsigned I=0;I<16;I++)assert(MtkWaveCyclicServiceNotifyConfirmed(&S));
  assert(S.Submitted==Submitted&&S.Suppressed==Suppressed+16); // paused: counted, not sent
  assert(Q.Calls==1&&Q.Refs==2&&G.Refs==1);
  assert(MtkWaveCyclicServiceResume(&S)==0&&S.Gate==0);
  assert(MtkWaveCyclicServiceNotifyConfirmed(&S)&&Q.Calls==2);
  assert(MtkWaveCyclicServicePause(&S)==0);
  // Close while paused still needs its independent downstream rundown proof.
  ProofStatus=STATUS_NOT_SUPPORTED;
  assert(MtkWaveCyclicServiceClose(&S,Proof,nullptr)==ProofStatus&&Q.Refs==2&&G.Refs==1);
  assert(!MtkWaveCyclicServiceNotifyConfirmed(&S));
  assert(MtkWaveCyclicServicePause(&S)==STATUS_DEVICE_NOT_READY);
  assert(MtkWaveCyclicServiceResume(&S)==STATUS_DEVICE_NOT_READY);
  ProofStatus=0;assert(MtkWaveCyclicServiceClose(&S,Proof,nullptr)==0&&Q.Refs==1&&!G.Refs);
  assert(MtkWaveCyclicServiceClose(&S,Proof,nullptr)==0);
 }
 // Paused suppressors may race final Close: they never dereference released
 // Port/Group pointers. Owner storage remains live until contenders are joined.
 for(unsigned Round=0;Round<100;Round++){
  Port Q;MTK_WAVECYCLIC_SERVICE S={};assert(MtkWaveCyclicServiceAcquire(&S,&Q)==0);
  assert(MtkWaveCyclicServicePause(&S)==0);
  std::atomic<bool> Started{false},Stop{false};
  std::thread N([&]{Started=true;while(!Stop.load())(void)MtkWaveCyclicServiceNotifyConfirmed(&S);});
  while(!Started.load())std::this_thread::yield();
  assert(MtkWaveCyclicServiceClose(&S,Proof,nullptr)==0);
  Stop=true;N.join();assert(!Q.Calls&&Q.Refs==1&&!G.Refs);
 }
 puts("WaveCyclic service group and Notify gate: 100 concurrent pause/resume rounds, 100 paused close races, retained rundown passed");
}
