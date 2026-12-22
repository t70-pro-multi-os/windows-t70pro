// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeDl1Interrupt.h"
#include <vector>
#include <cassert>
#include <atomic>
#include <thread>
#include <cstdio>
static unsigned Irql;static std::vector<unsigned> Order;
static NTSTATUS CreateStatus,ProofStatus;static bool NullGroup;static unsigned Proofs;
unsigned char KeGetCurrentIrql(){return (unsigned char)Irql;}
LONG InterlockedCompareExchange(volatile LONG *P,LONG N,LONG V){__atomic_compare_exchange_n(P,&V,N,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return V;}
LONG InterlockedExchange(volatile LONG *P,LONG V){return __atomic_exchange_n(P,V,__ATOMIC_SEQ_CST);}
LONG InterlockedDecrement(volatile LONG *P){return __atomic_sub_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedIncrement(volatile LONG *P){return __atomic_add_fetch(P,1,__ATOMIC_SEQ_CST);}
// portcls.sys: Notify only queues the group's DPC, which locks the group. The
// destructor removes a queued DPC without waiting for one another CPU already
// runs, so every Notify leaves such a DPC until KeFlushQueuedDpcs returns.
static std::atomic<bool> DpcRunning{false};static bool Detached;
void KeFlushQueuedDpcs(){assert(!Irql&&Detached);Detached=false;DpcRunning=false;}
struct Group:IServiceGroup {unsigned Refs=0;ULONG AddRef()override{return ++Refs;}ULONG Release()override{assert(Refs&&(Refs>1||!DpcRunning));return --Refs;}};static Group G,CG,FG;
static bool CaptureGroup,FmGroup;
NTSTATUS PcNewServiceGroup(PSERVICEGROUP *Out,PUNKNOWN O){assert(!O);if(CreateStatus)return CreateStatus;
 if(CaptureGroup){CG.Refs=1;*Out=&CG;return 0;}
 if(FmGroup){FG.Refs=1;*Out=&FG;return 0;}if(!NullGroup){G.Refs=1;*Out=&G;}return 0;}
static NTSTATUS Proof(void *){++Proofs;Detached=!ProofStatus;return ProofStatus;}
struct Port:IPortWaveCyclic {
 unsigned Refs=1;std::atomic<unsigned> Calls{0};std::atomic<bool> Hold{false},Entered{false};
 ULONG AddRef()override{return ++Refs;}ULONG Release()override{assert(Refs>1);return --Refs;}
 NTSTATUS Init(void *,void *,PUNKNOWN,PUNKNOWN,PRESOURCELIST)override{assert(false);return -1;}
 NTSTATUS NewMasterDmaChannel(IDmaChannel **,PUNKNOWN,PRESOURCELIST,ULONG,BOOLEAN,BOOLEAN,DMA_WIDTH,DMA_SPEED)override{assert(false);return -1;}
 void Notify(IServiceGroup *Group)override{assert(Group==&G&&Refs==2&&G.Refs==1);++Calls;DpcRunning=true;Order.push_back(3);Entered=true;while(Hold)std::this_thread::yield();}
};

struct CapturePort:IPortWaveCyclic {
 unsigned Refs=1,Calls=0;
 ULONG AddRef()override{return ++Refs;}ULONG Release()override{assert(Refs>1);return --Refs;}
 NTSTATUS Init(void *,void *,PUNKNOWN,PUNKNOWN,PRESOURCELIST)override{assert(false);return -1;}
 NTSTATUS NewMasterDmaChannel(IDmaChannel **,PUNKNOWN,PRESOURCELIST,ULONG,BOOLEAN,BOOLEAN,DMA_WIDTH,DMA_SPEED)override{assert(false);return -1;}
 void Notify(IServiceGroup *Group)override{assert(Group==&CG&&Refs==2&&CG.Refs==1);++Calls;DpcRunning=true;Order.push_back(7);}
};
struct FmPort:IPortWaveCyclic {
 unsigned Refs=1,Calls=0;
 ULONG AddRef()override{return ++Refs;}ULONG Release()override{assert(Refs>1);return --Refs;}
 NTSTATUS Init(void *,void *,PUNKNOWN,PUNKNOWN,PRESOURCELIST)override{assert(false);return -1;}
 NTSTATUS NewMasterDmaChannel(IDmaChannel **,PUNKNOWN,PRESOURCELIST,ULONG,BOOLEAN,BOOLEAN,DMA_WIDTH,DMA_SPEED)override{assert(false);return -1;}
 void Notify(IServiceGroup *Group)override{assert(Group==&FG&&Refs==2&&FG.Refs==1);++Calls;DpcRunning=true;Order.push_back(8);}
};
struct Io {ULONG Enabled,Status,Written;unsigned Fail,Reads,Writes;ULONG On=1;bool FailWrite=false;};
static NTSTATUS Read(void *V,ULONG Offset,ULONG *Out){
 auto I=(Io *)V;++I->Reads;Order.push_back(I->Reads);
 assert(Offset==0x3b4u||Offset==0x3a4u||Offset==0x3a0u);
 if(I->Fail==I->Reads)return STATUS_DEVICE_DATA_ERROR;
 *Out=Offset==0x3b4u?I->Enabled:Offset==0x3a4u?I->Status:I->On;return STATUS_SUCCESS;
}
static NTSTATUS Write(void *V,ULONG Offset,ULONG Value){
 auto I=(Io *)V;++I->Writes;Order.push_back(4);assert(Offset==0x3a8||Offset==0x3a0);
 if(I->FailWrite)return STATUS_DEVICE_DATA_ERROR;
 if(Offset==0x3a0)I->On=Value;else {I->Written=Value;I->Status&=~Value;}
 return STATUS_SUCCESS;
}
int main(){
 Port P;MTK_WAVECYCLIC_SERVICE Service={};assert(MtkWaveCyclicServiceAcquire(&Service,&P)==0);
 for(unsigned Bit=0;Bit<32;Bit++)for(unsigned Enable=0;Enable<2;Enable++){
  Io I={Enable?0xffffffffu:0u,1u<<Bit,0,0,0,0};
  MTK_AFE_DL1_INTERRUPT C={&I,Read,Write,&Service,true,0,0,0};Order.clear();auto Calls=P.Calls.load();
  ULONG Mask=I.Enabled&I.Status&0x87ffffffu;BOOLEAN Handled=MtkAfeDl1Interrupt(nullptr,&C);
  assert(Handled==(Mask!=0)&&!C.Faulted&&C.LastMask==Mask);
  assert(C.Calls==1&&C.Dl1==((Mask&1)?1:0)&&C.Unclaimed==(Mask?0:1)); // diagnostic counts
  assert(I.Reads==2&&I.Writes==(Mask!=0)&&P.Calls==Calls+((Mask&1)!=0));
  if(Mask)assert(I.Written==Mask&&Order.back()==4);
 }
 // Read failures fault without notification, then quiet the source: disable
 // the owned IRQ0 enable and clear every selected bit so the level line drops.
 for(unsigned Fail=1;Fail<=2;Fail++){
  Io I={0xffffffffu,0x80000003u,0,Fail,0,0};MTK_AFE_DL1_INTERRUPT C={&I,Read,Write,&Service,true,0,0,0};Order.clear();
  auto Calls=P.Calls.load();
  assert(MtkAfeDl1Interrupt(nullptr,&C)&&C.Faulted&&C.LastError==STATUS_DEVICE_DATA_ERROR);
  assert(P.Calls==Calls&&I.On==0&&I.Status==0&&I.Written==0x80000003u&&I.Writes==2);
  // A faulted ISR never notifies; with nothing left pending it is not claimed.
  auto Reads=I.Reads,Writes=I.Writes;I.Fail=0;
  assert(!MtkAfeDl1Interrupt(nullptr,&C)&&I.Reads==Reads+3&&I.Writes==Writes&&P.Calls==Calls);
  // A source that re-latches while faulted is still cleared and claimed.
  I.Status=0x80000001u;
  assert(MtkAfeDl1Interrupt(nullptr,&C)&&!I.Status&&P.Calls==Calls);
 }
 {
  // Clear failure after notification: claimed, faulted, retried while faulted.
  Io I={0xffffffffu,0x80000003u,0,0,0,0};I.FailWrite=true;
  MTK_AFE_DL1_INTERRUPT C={&I,Read,Write,&Service,true,0,0,0};Order.clear();auto Calls=P.Calls.load();
  assert(MtkAfeDl1Interrupt(nullptr,&C)&&C.Faulted&&C.LastError==STATUS_DEVICE_DATA_ERROR);
  assert((Order==std::vector<unsigned>{1,2,3,4,3,4,4,5,4})&&P.Calls==Calls+1&&I.Status==0x80000003u);
  I.FailWrite=false;
  assert(MtkAfeDl1Interrupt(nullptr,&C)&&!I.Status&&!I.On&&P.Calls==Calls+1);
  // Removal forbids all register access even while faulted.
  I.Status=1;auto Reads=I.Reads,Writes=I.Writes;C.Removed=1;
  assert(!MtkAfeDl1Interrupt(nullptr,&C)&&I.Reads==Reads&&I.Writes==Writes);
 }
 // Suppressed software service during pause is still a handled device IRQ:
 // acknowledge in the same stock order, without turning pause into ISR fault.
 assert(MtkWaveCyclicServicePause(&Service)==0);
 {Io X={1,1,0,0,0,0};MTK_AFE_DL1_INTERRUPT H={&X,Read,Write,&Service,true,0,0,0};
  Order.clear();auto Before=P.Calls.load();
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&X.Written==1&&P.Calls==Before);
  assert((Order==std::vector<unsigned>{1,2,4}));}
 assert(MtkWaveCyclicServiceResume(&Service)==0);
 {Io X={1,1,0,0,0,0};MTK_AFE_DL1_INTERRUPT H={&X,Read,Write,&Service,true,0,0,0};
  volatile LONG Gate=1;H.AccessClosed=&Gate;
  auto Before=P.Calls.load();
  assert(!MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&!X.Reads&&!X.Writes&&P.Calls==Before);
  Gate=0;
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&X.Written==1&&P.Calls==Before+1);}
 {Io X={1,1,0,0,0,0};MTK_AFE_DL1_INTERRUPT H={&X,Read,Write,&Service,true,0,0,0};
  Order.clear();auto Before=P.Calls.load();
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&P.Calls==Before+1);
  assert((Order==std::vector<unsigned>{1,2,3,4}));}
 {
  // IRQ13 (VUL12 microphone): notified only through the attached capture
  // service, before the shared clear; the speaker service is untouched.
  CapturePort CP;MTK_WAVECYCLIC_SERVICE Mic={};CaptureGroup=true;
  assert(MtkWaveCyclicServiceAcquire(&Mic,&CP)==0);CaptureGroup=false;
  Io X={0x2001,0x2000,0,0,0,0};X.On=0x2001;MTK_AFE_DL1_INTERRUPT H={&X,Read,Write,&Service,true,0,0,0};
  H.CaptureService=&Mic;Order.clear();auto Before=P.Calls.load();
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&CP.Calls==1&&P.Calls==Before&&X.Written==0x2000);
  assert((Order==std::vector<unsigned>{1,2,7,4}));
  // Both at once: speaker first, then microphone, one clear.
  X.Status=0x2001;Order.clear();
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&CP.Calls==2&&P.Calls==Before+1&&X.Written==0x2001);
  assert((Order==std::vector<unsigned>{3,4,3,7,4}));
  // Detached: IRQ13 is clear-only, never a fault.
  H.CaptureService=nullptr;X.Status=0x2000;
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&!H.CaptureFaulted&&CP.Calls==2&&X.Written==0x2000);
  // A paused microphone service accepts without submitting.
  H.CaptureService=&Mic;assert(MtkWaveCyclicServicePause(&Mic)==0);X.Status=0x2000;
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.CaptureFaulted&&CP.Calls==2&&H.CaptureService==&Mic);
  assert(MtkWaveCyclicServiceResume(&Mic)==0);
  // A refused microphone notification (service closing) stops only IRQ13.
  assert(MtkWaveCyclicServiceClose(&Mic,Proof,nullptr)==0&&CP.Refs==1&&CG.Refs==0);
  X.Status=0x2001;X.On=0x2001;Before=P.Calls.load();
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&H.CaptureFaulted&&!H.CaptureService);
  assert(X.On==0x0001&&X.Written==0x2001&&!X.Status&&P.Calls==Before+1&&CP.Calls==2);
  // If IRQ13 cannot be turned off, the whole domain faults and goes quiet.
  Io Y={0x2000,0x2000,0,0,0,0};Y.On=0x2001;MTK_AFE_DL1_INTERRUPT K={&Y,Read,Write,&Service,true,0,0,0};
  K.CaptureService=&Mic;Y.Fail=3;
  assert(MtkAfeDl1Interrupt(nullptr,&K)&&K.Faulted&&K.CaptureFaulted&&!K.CaptureService&&!Y.Status&&!Y.On);
  // Faulted quiet turns both owned enables off.
  Io Z={0x2001,0x2001,0,0,0,0};Z.On=0x2001|0x40;MTK_AFE_DL1_INTERRUPT Q={&Z,Read,Write,&Service,true,1,0,0};
  assert(MtkAfeDl1Interrupt(nullptr,&Q)&&Z.On==0x40&&!Z.Status);
 }
 {
  // IRQ14 (VUL2 FM capture): notified only through the attached FM service,
  // after the speaker and the microphone, before the one shared clear.
  CapturePort CP;MTK_WAVECYCLIC_SERVICE Mic={};CaptureGroup=true;
  assert(MtkWaveCyclicServiceAcquire(&Mic,&CP)==0);CaptureGroup=false;
  FmPort FP;MTK_WAVECYCLIC_SERVICE Fm={};FmGroup=true;
  assert(MtkWaveCyclicServiceAcquire(&Fm,&FP)==0);FmGroup=false;
  Io X={0x6001,0x4000,0,0,0,0};X.On=0x6001;MTK_AFE_DL1_INTERRUPT H={&X,Read,Write,&Service,true,0,0,0};
  H.CaptureService=&Mic;H.FmService=&Fm;Order.clear();auto Before=P.Calls.load();
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&FP.Calls==1&&CP.Calls==0&&P.Calls==Before&&X.Written==0x4000&&H.Fm==1);
  assert((Order==std::vector<unsigned>{1,2,8,4}));
  X.Status=0x6001;Order.clear();
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&FP.Calls==2&&CP.Calls==1&&P.Calls==Before+1&&X.Written==0x6001&&H.Fm==2);
  assert((Order==std::vector<unsigned>{3,4,3,7,8,4}));
  // Not running: IRQ14 is not routed to the AP (AFE_IRQ_MCU_EN bit 14 off),
  // so a set IRQ14 status is never selected, cleared, notified or claimed.
  X.Enabled=0x2001;X.Status=0x4000;LONG Unclaimed=H.Unclaimed;unsigned Writes=X.Writes;
  assert(!MtkAfeDl1Interrupt(nullptr,&H)&&H.Unclaimed==Unclaimed+1&&X.Writes==Writes&&X.Status==0x4000&&FP.Calls==2&&H.Fm==2);
  // ... also next to a serviced source: only that source is cleared.
  X.Status=0x4001;
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&X.Written==1&&X.Status==0x4000&&FP.Calls==2&&!H.Faulted);
  X.Status=0;X.Enabled=0x6001;
  // Routed but detached: IRQ14 is clear-only, never a fault.
  H.FmService=nullptr;X.Status=0x4000;
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&!H.FmFaulted&&FP.Calls==2&&X.Written==0x4000);
  // A paused FM service accepts without submitting.
  H.FmService=&Fm;assert(MtkWaveCyclicServicePause(&Fm)==0);X.Status=0x4000;
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.FmFaulted&&FP.Calls==2&&H.FmService==&Fm);
  assert(MtkWaveCyclicServiceResume(&Fm)==0);
  // A storm of IRQ14 while running: every period notified and cleared.
  for(unsigned N=0;N<1000;N++){X.Status=0x4000;assert(MtkAfeDl1Interrupt(nullptr,&H)&&!X.Status);}
  assert(FP.Calls==1002&&!H.Faulted&&!H.FmFaulted&&X.On==0x6001);
  // A refused FM notification (service closing) stops only IRQ14: the
  // speaker and the microphone keep their sources and notifications.
  assert(MtkWaveCyclicServiceClose(&Fm,Proof,nullptr)==0&&FP.Refs==1&&FG.Refs==0);
  X.Status=0x6001;Before=P.Calls.load();auto Mics=CP.Calls;
  assert(MtkAfeDl1Interrupt(nullptr,&H)&&!H.Faulted&&H.FmFaulted&&!H.FmService&&!H.CaptureFaulted&&H.CaptureService==&Mic);
  assert(X.On==0x2001&&X.Written==0x6001&&!X.Status&&P.Calls==Before+1&&CP.Calls==Mics+1&&FP.Calls==1002);
  // A level IRQ14 that re-asserts while IRQ14_MCU_ON stays on would storm;
  // once the refusal turned it off, the source is gone and calls go unclaimed.
  Unclaimed=H.Unclaimed;
  for(unsigned N=0;N<100;N++){if(X.On&0x4000)X.Status|=0x4000;assert(!MtkAfeDl1Interrupt(nullptr,&H));}
  assert(H.Unclaimed==Unclaimed+100&&!H.Faulted);
  // If IRQ14 cannot be turned off, the whole domain faults and goes quiet.
  MTK_WAVECYCLIC_SERVICE Fm2={};FmGroup=true;assert(MtkWaveCyclicServiceAcquire(&Fm2,&FP)==0);FmGroup=false;
  assert(MtkWaveCyclicServiceClose(&Fm2,Proof,nullptr)==0);
  Io Y={0x4000,0x4000,0,0,0,0};Y.On=0x6001;MTK_AFE_DL1_INTERRUPT K={&Y,Read,Write,&Service,true,0,0,0};
  K.FmService=&Fm2;Y.Fail=3;
  assert(MtkAfeDl1Interrupt(nullptr,&K)&&K.Faulted&&K.FmFaulted&&!K.FmService&&!Y.Status&&!Y.On);
  // Faulted quiet turns all three owned enables off, other bits kept.
  Io Z={0x6001,0x6001,0,0,0,0};Z.On=0x6001|0x40;MTK_AFE_DL1_INTERRUPT Q={&Z,Read,Write,&Service,true,1,0,0};
  assert(MtkAfeDl1Interrupt(nullptr,&Q)&&Z.On==0x40&&!Z.Status);
  assert(MtkWaveCyclicServiceClose(&Mic,Proof,nullptr)==0);
 }
 Io I={1,1,0,0,0,0};MTK_AFE_DL1_INTERRUPT C={&I,Read,Write,&Service,false,0,0,0};
 assert(!MtkAfeDl1Interrupt(nullptr,&C)&&!I.Reads);C.DomainExclusive=true;
 assert(MtkWaveCyclicServiceClose(&Service,Proof,nullptr)==0);
 // Refused notification still clears the selected bit, then quiets IRQ0.
 assert(MtkAfeDl1Interrupt(nullptr,&C)&&C.Faulted&&I.Written==1&&!I.Status&&!I.On);
 puts("AFE fixed DL1 IRQ0, VUL12 IRQ13 and VUL2 IRQ14 ISR: all 32 status bits, source order, failures, faulted quiet/claim, unrouted IRQ14, IRQ14 storm, microphone-only and FM-only stop and notification quarantine passed");
}
