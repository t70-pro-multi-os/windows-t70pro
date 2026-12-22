// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioExportOwner.h"
#include <stdint.h>
#include <string.h>
namespace {
constexpr LONG Closing=0x40000000;
constexpr ULONG Tag=0x58413754; // T7AX
const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
const GUID StreamId={0xb4c90a28,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID ChannelId={0x22c6ac61,0x851b,0x11d0,{0x9a,0x7f,0,0xaa,0,0x38,0xac,0xfe}};
bool Same(REFIID A,const GUID &B){return !memcmp(&A,&B,sizeof A);}
void Add(volatile LONG *P,ULONG N){
 LONG V=InterlockedCompareExchange(P,0,0);
 for(;;){LONG Old=InterlockedCompareExchange(P,(LONG)((ULONG)V+N),V);if(Old==V)return;V=Old;}
}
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
struct Life {
 volatile LONG Refs=1;MTK_AUDIO_EXPORT_OWNER *Owner;PUNKNOWN Parent;
 Life(MTK_AUDIO_EXPORT_OWNER *O,PUNKNOWN P):Owner(O),Parent(P){P->AddRef();}
};
#define COMMON(Type,Interface,Id) \
 static void *operator new(size_t,void *P)noexcept{return P;} \
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID I,void **Out)override{ \
  if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr; \
  if(!Same(I,Unknown)&&!Same(I,Id))return STATUS_NOINTERFACE; \
  *Out=static_cast<Interface *>(this);AddRef();return STATUS_SUCCESS;} \
 STDMETHODIMP_(ULONG) AddRef()override{return (ULONG)InterlockedIncrement(&L.Refs);} \
 STDMETHODIMP_(ULONG) Release()override{ \
  LONG N=InterlockedDecrement(&L.Refs);if(!N){ \
   auto O=L.Owner;auto P=L.Parent;Target->Release();this->~Type(); \
   ExFreePoolWithTag(this,Tag);InterlockedDecrement(&O->Gate);P->Release();} \
  return (ULONG)N;}
class Stream final:public IMiniportWaveCyclicStream {
 Life L;PMINIPORTWAVECYCLICSTREAM Target;
 // Keep the exported DMA channel alive for the full lifetime of the stream.
 PDMACHANNEL Channel;
public:
 Stream(MTK_AUDIO_EXPORT_OWNER *O,PUNKNOWN P,PMINIPORTWAVECYCLICSTREAM T,PDMACHANNEL D)
  :L(O,P),Target(T),Channel(D){T->AddRef();D->AddRef();}
 ~Stream(){Channel->Release();}
 COMMON(Stream,IMiniportWaveCyclicStream,StreamId)
 STDMETHODIMP_(NTSTATUS) SetFormat(PKSDATAFORMAT F)override{Work W(L.Owner);if(!W.Entered){return STATUS_DEVICE_NOT_READY;}return Target->SetFormat(F);}
 STDMETHODIMP_(ULONG) SetNotificationFreq(ULONG I,PULONG N)override{Work W(L.Owner);if(!W.Entered){return 0;}return Target->SetNotificationFreq(I,N);}
 STDMETHODIMP_(NTSTATUS) SetState(KSSTATE S)override{Work W(L.Owner);if(!W.Entered){return STATUS_DEVICE_NOT_READY;}return Target->SetState(S);}
 STDMETHODIMP_(NTSTATUS) GetPosition(PULONG P)override{Work W(L.Owner);if(!W.Entered){return STATUS_DEVICE_NOT_READY;}return Target->GetPosition(P);}
 STDMETHODIMP_(NTSTATUS) NormalizePhysicalPosition(PLONGLONG P)override{Work W(L.Owner);if(!W.Entered){return STATUS_DEVICE_NOT_READY;}return Target->NormalizePhysicalPosition(P);}
 STDMETHODIMP_(void) Silence(void *P,ULONG N)override{Work W(L.Owner);if(!W.Entered){return;}Target->Silence(P,N);}
};
class Channel final:public IDmaChannel {
 Life L;PDMACHANNEL Target;
public:
 Channel(MTK_AUDIO_EXPORT_OWNER *O,PUNKNOWN P,PDMACHANNEL T):L(O,P),Target(T){T->AddRef();}
 COMMON(Channel,IDmaChannel,ChannelId)
 STDMETHODIMP_(NTSTATUS) AllocateBuffer(ULONG N,PPHYSICAL_ADDRESS A)override{Work W(L.Owner);if(!W.Entered){return STATUS_DEVICE_NOT_READY;}return Target->AllocateBuffer(N,A);}
 STDMETHODIMP_(void) FreeBuffer()override{Work W(L.Owner);if(!W.Entered){return;}Target->FreeBuffer();}
 STDMETHODIMP_(ULONG) TransferCount()override{Work W(L.Owner);if(!W.Entered){return 0;}return Target->TransferCount();}
 // IDmaChannel describes the allocated buffer until FreeBuffer. Factory
 // release drains every export before freeing that buffer. Quiescing
 // hardware work therefore cannot change its reported address or size.
 STDMETHODIMP_(ULONG) MaximumBufferSize()override{return Target->MaximumBufferSize();}
 STDMETHODIMP_(ULONG) AllocatedBufferSize()override{return Target->AllocatedBufferSize();}
 STDMETHODIMP_(ULONG) BufferSize()override{return Target->BufferSize();}
 STDMETHODIMP_(void) SetBufferSize(ULONG N)override{Work W(L.Owner);if(!W.Entered){return;}Target->SetBufferSize(N);}
 STDMETHODIMP_(void *) SystemAddress()override{return Target->SystemAddress();}
 STDMETHODIMP_(PHYSICAL_ADDRESS) PhysicalAddress()override{return Target->PhysicalAddress();}
 STDMETHODIMP_(PADAPTER_OBJECT) GetAdapterObject()override{Work W(L.Owner);if(!W.Entered){return nullptr;}return Target->GetAdapterObject();}
 STDMETHODIMP_(void) CopyTo(void *D,void *S,ULONG N)override{Work W(L.Owner);if(!W.Entered){return;}
  InterlockedIncrement(&L.Owner->CopyCalls);Add(&L.Owner->CopyBytes,N);Target->CopyTo(D,S,N);}
 STDMETHODIMP_(void) CopyFrom(void *D,void *S,ULONG N)override{Work W(L.Owner);if(!W.Entered){return;}Target->CopyFrom(D,S,N);}
};
#undef COMMON
}
NTSTATUS MtkAudioExportWrap(MTK_AUDIO_EXPORT_OWNER *O,PUNKNOWN P,
 PMINIPORTWAVECYCLICSTREAM S,PDMACHANNEL D,
 PMINIPORTWAVECYCLICSTREAM *OutS,PDMACHANNEL *OutD){
 if(!O||!P||!S||!D||!OutS||!OutD||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 uintptr_t A[]={(uintptr_t)O,(uintptr_t)OutS,(uintptr_t)OutD};
 size_t N[]={sizeof(*O),sizeof(*OutS),sizeof(*OutD)};
 for(unsigned I=0;I<3;I++){
  if(N[I]>UINTPTR_MAX-A[I])return STATUS_INVALID_PARAMETER;
  for(unsigned J=0;J<I;J++)if(A[I]<A[J]+N[J]&&A[J]<A[I]+N[I])return STATUS_INVALID_PARAMETER;
 }
 LONG V=InterlockedCompareExchange(&O->Gate,0,0);
 for(;;){if(V<0||(V&Closing)||V>Closing-3)return STATUS_DEVICE_NOT_READY;
  LONG Old=InterlockedCompareExchange(&O->Gate,V+2,V);if(Old==V)break;V=Old;}
 void *MS=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(Stream),Tag);
 void *MD=MS?ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(Channel),Tag):nullptr;
 if(!MD){
  if(MS)ExFreePoolWithTag(MS,Tag);
  InterlockedDecrement(&O->Gate);InterlockedDecrement(&O->Gate);
  return STATUS_INSUFFICIENT_RESOURCES;
 }
 auto WD=new(MD) Channel(O,P,D);
 *OutS=new(MS) Stream(O,P,S,WD);
 *OutD=WD;
 return STATUS_SUCCESS;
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
