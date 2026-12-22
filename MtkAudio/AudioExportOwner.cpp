// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioExportOwner.h"
#include <stdint.h>
#include <string.h>
namespace {
constexpr LONG Closing=0x40000000;
constexpr ULONG Tag=0x58413754; // T7AX
const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
const GUID StreamId={0xb4c90a28,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
// Lock-free admission works at the forwarded interface's original IRQL.
struct Work {
 MTK_AUDIO_EXPORT_OWNER *Owner;
 bool Entered=false;
 explicit Work(MTK_AUDIO_EXPORT_OWNER *O):Owner(O){
  LONG V=InterlockedCompareExchange(&O->WorkGate,0,0);
  for(;;){
   if(V<0||(V&Closing)||V==Closing-1)return;
   LONG Old=InterlockedCompareExchange(&O->WorkGate,V+1,V);
   if(Old==V){Entered=true;return;}V=Old;
  }
 }
 ~Work(){if(Entered)InterlockedDecrement(&Owner->WorkGate);}
};
// An admitted PASSIVE_LEVEL state call, one at a time per exported stream. M
// is null when the call was not admitted.
struct Serial {
 Work W;KMUTEX *M=nullptr;
 Serial(MTK_AUDIO_EXPORT_OWNER *O,KMUTEX *X):W(O){
  if(W.Entered){M=X;(void)KeWaitForSingleObject(M,Executive,KernelMode,FALSE,nullptr);}
 }
 ~Serial(){if(M)(void)KeReleaseMutex(M,FALSE);}
};
class Stream final:public IMiniportWaveCyclicStream {
 volatile LONG Refs=1;MTK_AUDIO_EXPORT_OWNER *Owner;PUNKNOWN Parent;PMINIPORTWAVECYCLICSTREAM Target;
 // portcls.sys (10.0.26100) CPortPinWaveCyclic::Close walks a closing pin's
 // stream to STOP (DistributeDeviceState) before it takes any port mutex,
 // while CPortPinWaveCyclic::PowerNotify calls SetState on the same stream
 // under the port's control mutex. The pin leaves the port's pin list, which
 // a power notification holds, before it releases the stream, so a waiter
 // here never outlives this object.
 KMUTEX State;
public:
 static void *operator new(size_t,void *P)noexcept{return P;}
 Stream(MTK_AUDIO_EXPORT_OWNER *O,PUNKNOWN P,PMINIPORTWAVECYCLICSTREAM T):Owner(O),Parent(P),Target(T){
  KeInitializeMutex(&State,0);P->AddRef();T->AddRef();
 }
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID I,void **Out)override{
  if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
  if(memcmp(&I,&Unknown,sizeof I)&&memcmp(&I,&StreamId,sizeof I))return STATUS_NOINTERFACE;
  *Out=static_cast<IMiniportWaveCyclicStream *>(this);AddRef();return STATUS_SUCCESS;
 }
 STDMETHODIMP_(ULONG) AddRef()override{return (ULONG)InterlockedIncrement(&Refs);}
 STDMETHODIMP_(ULONG) Release()override{
  LONG N=InterlockedDecrement(&Refs);
  if(!N){
   auto O=Owner;auto P=Parent;Target->Release();this->~Stream();
   ExFreePoolWithTag(this,Tag);InterlockedDecrement(&O->Gate);P->Release();
  }
  return (ULONG)N;
 }
 STDMETHODIMP_(NTSTATUS) SetFormat(PKSDATAFORMAT F)override{
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  Serial L(Owner,&State);if(!L.M){return STATUS_DEVICE_NOT_READY;}return Target->SetFormat(F);
 }
 STDMETHODIMP_(ULONG) SetNotificationFreq(ULONG I,PULONG N)override{
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return 0;
  Serial L(Owner,&State);if(!L.M){return 0;}return Target->SetNotificationFreq(I,N);
 }
 STDMETHODIMP_(NTSTATUS) SetState(KSSTATE S)override{
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  Serial L(Owner,&State);if(!L.M){return STATUS_DEVICE_NOT_READY;}return Target->SetState(S);
 }
 STDMETHODIMP_(NTSTATUS) GetPosition(PULONG P)override{Work W(Owner);if(!W.Entered){return STATUS_DEVICE_NOT_READY;}return Target->GetPosition(P);}
 STDMETHODIMP_(NTSTATUS) NormalizePhysicalPosition(PLONGLONG P)override{Work W(Owner);if(!W.Entered){return STATUS_DEVICE_NOT_READY;}return Target->NormalizePhysicalPosition(P);}
 STDMETHODIMP_(void) Silence(void *P,ULONG N)override{Work W(Owner);if(!W.Entered){return;}Target->Silence(P,N);}
};
}
NTSTATUS MtkAudioExportWrap(MTK_AUDIO_EXPORT_OWNER *O,PUNKNOWN P,
 PMINIPORTWAVECYCLICSTREAM S,PMINIPORTWAVECYCLICSTREAM *Out){
 if(!O||!P||!S||!Out||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 const uintptr_t A=(uintptr_t)O,B=(uintptr_t)Out;
 if(sizeof(*O)>UINTPTR_MAX-A||sizeof(*Out)>UINTPTR_MAX-B||(A<B+sizeof(*Out)&&B<A+sizeof(*O)))return STATUS_INVALID_PARAMETER;
 LONG V=InterlockedCompareExchange(&O->Gate,0,0);
 for(;;){if(V<0||(V&Closing)||V>Closing-2)return STATUS_DEVICE_NOT_READY;
  LONG Old=InterlockedCompareExchange(&O->Gate,V+1,V);if(Old==V)break;V=Old;}
 void *M=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(Stream),Tag);
 if(!M){InterlockedDecrement(&O->Gate);return STATUS_INSUFFICIENT_RESOURCES;}
 *Out=new(M) Stream(O,P,S);return STATUS_SUCCESS;
}
NTSTATUS MtkAudioExportQuiesce(MTK_AUDIO_EXPORT_OWNER *O){
 if(!O||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 // Close Wrap admission too; existing proxies remain independently referenced.
 LONG V=InterlockedCompareExchange(&O->Gate,0,0);
 for(;;){if(V<0)return STATUS_INVALID_DEVICE_STATE;
  LONG Old=InterlockedCompareExchange(&O->Gate,V|Closing,V);if(Old==V)break;V=Old;}
 V=InterlockedCompareExchange(&O->WorkGate,0,0);
 for(;;){if(V<0)return STATUS_INVALID_DEVICE_STATE;
  LONG Old=InterlockedCompareExchange(&O->WorkGate,V|Closing,V);if(Old==V)break;V=Old;}
 return InterlockedCompareExchange(&O->WorkGate,0,0)==Closing?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
NTSTATUS MtkAudioExportRecycle(MTK_AUDIO_EXPORT_OWNER *O){
 if(!O||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 LONG V=InterlockedCompareExchange(&O->Gate,0,0);
 if(V<0||(V&Closing))return STATUS_DEVICE_NOT_READY;
 return V?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
}
NTSTATUS MtkAudioExportDrain(MTK_AUDIO_EXPORT_OWNER *O){
 NTSTATUS S=MtkAudioExportQuiesce(O);
 if(S!=STATUS_SUCCESS)return S;
 return InterlockedCompareExchange(&O->Gate,0,0)==Closing?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
