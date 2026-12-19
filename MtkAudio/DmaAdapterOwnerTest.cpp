// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "DmaAdapterOwner.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
static unsigned Checks,Irql,PdoRefs,PutCalls,GetCalls;static bool FailGet;
static DMA_OPERATIONS Ops;static DMA_ADAPTER Adapter;
static PDEVICE_OBJECT Pdo=(PDEVICE_OBJECT)(uintptr_t)0x1234;
#define C(X) do{++Checks;assert(X);}while(0)
unsigned char KeGetCurrentIrql(){return (unsigned char)Irql;}
void *ExAllocatePool2(uint64_t,size_t N,ULONG){return calloc(1,N);}
void ExFreePoolWithTag(void *P,ULONG){free(P);}
LONG InterlockedIncrement(volatile LONG *P){return ++*P;}
LONG InterlockedDecrement(volatile LONG *P){return --*P;}
void ObReferenceObject(void *P){C(P==Pdo);++PdoRefs;}
void ObDereferenceObject(void *P){C(P==Pdo&&PdoRefs==1);--PdoRefs;}
static void Put(PDMA_ADAPTER A){C(A==&Adapter&&PdoRefs==1);++PutCalls;}
PDMA_ADAPTER IoGetDmaAdapter(PDEVICE_OBJECT P,DEVICE_DESCRIPTION *D,PULONG N){
 C(P==Pdo&&PdoRefs==1);++GetCalls;
 C(D->Version==DEVICE_DESCRIPTION_VERSION3&&D->DmaAddressWidth==34&&D->Master&&!D->ScatterGather&&D->InterfaceType==InterfaceTypeUndefined);
 *N=7;return FailGet?nullptr:&Adapter;
}
class Parent:public IUnknown{public:ULONG Refs=1;ULONG AddRef()override{return ++Refs;}ULONG Release()override{return --Refs;}};
static NTSTATUS Init(void *,PUNKNOWN,PRESOURCELIST,PPORTWAVERT){return STATUS_SUCCESS;}
static NTSTATUS Stream(void *,PPORTWAVERTSTREAM,ULONG,PKSDATAFORMAT,PMINIPORTWAVERTSTREAM *){return STATUS_DEVICE_NOT_READY;}
static NTSTATUS Confirm(void *P){return *(NTSTATUS *)P;}
static unsigned Maps,Unmaps;static NTSTATUS MapResult;static bool RaiseCreate,RaiseFree;
static MTK_WAVERT_MDL_OWNER *Backing;static MTK_DMA_ADAPTER_OWNER *AdapterOwner;
static NTSTATUS Map(PDMA_ADAPTER A,PMDL M,DMA_COMMON_BUFFER_EXTENDED_CONFIGURATION *L,ULONG N,PHYSICAL_ADDRESS *Out){
 C(A==&Adapter&&M==Backing->Mdl&&N==1&&L->LogicalAddressLimits.MaximumAddress.QuadPart==0x3ffffffffLL);
 C(AdapterOwner->Users==1&&Backing->Uses==1);++Maps;Out->QuadPart=0x100000000LL;
 if(RaiseCreate)Irql=2;return MapResult;
}
static void Unmap(PDMA_ADAPTER A,ULONG N,PHYSICAL_ADDRESS L,void *Cpu,BOOLEAN Cache){
 C(A==&Adapter&&N==4096&&L.QuadPart==0x100000000LL&&Cpu==Backing->Cpu&&Cache==FALSE);
 C(AdapterOwner->Users==1&&Backing->Uses==1);++Unmaps;if(RaiseFree)Irql=2;
}
int main(){
 Parent ParentOwner;MTK_WAVERT_MINIPORT_PROVIDER Provider={nullptr,Init,Stream};MtkWaveRtMiniport *M=nullptr;
 C(MtkWaveRtMiniport::Create(&ParentOwner,Provider,&M)==0);
 MTK_DMA_ADAPTER_OWNER O={};MTK_DMA_ADAPTER_USE Use={};PDMA_ADAPTER Out=nullptr;
 C(MtkDmaAdapterOpen(&O,M,Pdo)==STATUS_DEVICE_NOT_READY&&GetCalls==0&&!O.Adapter);
 unsigned char Fake[2]={};C(M->Init(nullptr,(PRESOURCELIST)&Fake[0],(PPORTWAVERT)&Fake[1])==0);
 Ops.Size=sizeof Ops;Ops.PutDmaAdapter=Put;Adapter={1,sizeof Adapter,&Ops};
 FailGet=true;C(MtkDmaAdapterOpen(&O,M,Pdo)==STATUS_INSUFFICIENT_RESOURCES&&!PdoRefs&&!O.Adapter);FailGet=false;
 Irql=2;C(MtkDmaAdapterOpen(&O,M,Pdo)==STATUS_INVALID_PARAMETER);Irql=0;
 C(MtkDmaAdapterOpen(&O,M,nullptr)==STATUS_INVALID_PARAMETER);
 C(MtkDmaAdapterOpen(&O,M,Pdo)==0&&O.MapRegisters==7&&PdoRefs==1);
 unsigned Gets=GetCalls;C(MtkDmaAdapterOpen(&O,M,Pdo)==STATUS_INVALID_DEVICE_STATE&&GetCalls==Gets);
 // Miniport's last caller reference may go away; adapter retains it and owner.
 C(M->Release()==1&&ParentOwner.Refs==2);
 O.Users=UINT32_MAX;C(MtkDmaAdapterBegin(&O,&Use,&Out)==STATUS_INVALID_DEVICE_STATE&&!Use.Owner&&!Out);O.Users=0;
 C(MtkDmaAdapterBegin(&O,&Use,&Out)==0&&Out==&Adapter&&O.Users==1);
 MTK_DMA_ADAPTER_USE Nested={};PDMA_ADAPTER NestedOut=nullptr;
 C(MtkDmaAdapterBegin(&O,&Nested,&NestedOut)==0&&O.Users==2&&NestedOut==&Adapter);
 Irql=2;C(MtkDmaAdapterClose(&O,nullptr,nullptr)==STATUS_INVALID_PARAMETER&&!O.Closing&&O.Users==2);
 C(MtkDmaAdapterEnd(&O,&Nested)==STATUS_INVALID_PARAMETER&&Nested.Owner==&O&&O.Users==2);Irql=0;
 C(MtkDmaAdapterEnd(&O,&Nested)==0&&O.Users==1);
 C(MtkDmaAdapterBegin(&O,&Use,&Out)==STATUS_INVALID_DEVICE_STATE);
 NTSTATUS Proof=STATUS_SUCCESS;
 C(MtkDmaAdapterClose(&O,Confirm,&Proof)==STATUS_INVALID_DEVICE_STATE&&!PutCalls&&O.Closing);
 MTK_DMA_ADAPTER_USE Other={};Out=nullptr;
 C(MtkDmaAdapterBegin(&O,&Other,&Out)==STATUS_INVALID_DEVICE_STATE&&!Out);
 C(MtkDmaAdapterEnd(&O,&Other)==STATUS_INVALID_DEVICE_STATE);
 C(MtkDmaAdapterEnd(&O,&Use)==0&&!Use.Owner);
 C(MtkDmaAdapterEnd(&O,&Use)==STATUS_INVALID_DEVICE_STATE);
 C(MtkDmaAdapterClose(&O,nullptr,nullptr)==STATUS_DEVICE_NOT_READY&&!PutCalls);
 Proof=0x103;C(MtkDmaAdapterClose(&O,Confirm,&Proof)==STATUS_DEVICE_NOT_READY&&!PutCalls);
 Proof=STATUS_IO_TIMEOUT;C(MtkDmaAdapterClose(&O,Confirm,&Proof)==Proof&&!PutCalls&&PdoRefs==1);
 Proof=0;C(MtkDmaAdapterClose(&O,Confirm,&Proof)==0&&PutCalls==1&&!PdoRefs&&ParentOwner.Refs==1);
 C(MtkDmaAdapterClose(&O,nullptr,nullptr)==0&&PutCalls==1);
 // Actual adapter lease -> existing MDL-to-DMA mapping -> reverse release.
 C(MtkWaveRtMiniport::Create(&ParentOwner,Provider,&M)==0);C(M->Init(nullptr,(PRESOURCELIST)&Fake[0],(PPORTWAVERT)&Fake[1])==0);
 C(MtkDmaAdapterOpen(&O,M,Pdo)==0);AdapterOwner=&O;
 alignas(PAGE_SIZE) static unsigned char Ram[PAGE_SIZE];MDL Mdl={};Mdl.ByteCount=PAGE_SIZE;
 MTK_WAVERT_MDL_OWNER B={reinterpret_cast<IPortWaveRTStream *>(1),&Mdl,Ram,PAGE_SIZE,0};Backing=&B;
 MTK_WAVERT_OWNED_DMA Bound={};Ops.FreeCommonBuffer=Unmap;Ops.CreateCommonBufferFromMdl=Map;
 MapResult=STATUS_INSUFFICIENT_RESOURCES;
 C(MtkWaveRtOwnedDmaAcquire(&Bound,&B,&O)==MapResult&&!O.Users&&!B.Uses&&!Bound.AdapterUse.Owner&&!Unmaps);
 RaiseCreate=true;
 C(MtkWaveRtOwnedDmaAcquire(&Bound,&B,&O)==STATUS_INVALID_PARAMETER&&O.Users==1&&B.Uses==1&&Bound.Mapping.LeaseHeld);
 Irql=0;RaiseCreate=false;C(MtkDmaAdapterClose(&O,Confirm,&Proof)==STATUS_INVALID_DEVICE_STATE);
 C(MtkWaveRtOwnedDmaRelease(&Bound)==0&&!O.Users&&!B.Uses);
 // Closing stays closed; no new mapping may slip in while recovery drains.
 unsigned BeforeMaps=Maps;C(MtkWaveRtOwnedDmaAcquire(&Bound,&B,&O)==STATUS_INVALID_DEVICE_STATE&&Maps==BeforeMaps);
 C(MtkDmaAdapterClose(&O,Confirm,&Proof)==0);C(MtkDmaAdapterOpen(&O,M,Pdo)==0);
 MapResult=STATUS_SUCCESS;C(MtkWaveRtOwnedDmaAcquire(&Bound,&B,&O)==0&&O.Users==1&&B.Uses==1&&Bound.Mapping.Mapped);
 C(MtkWaveRtOwnedDmaAcquire(&Bound,&B,&O)==STATUS_INVALID_DEVICE_STATE);
 C(MtkWaveRtMdlRelease(&B)==STATUS_INVALID_DEVICE_STATE);
 C(MtkWaveRtDmaBeginUse(&Bound.Mapping)==0);
 unsigned BeforeUnmaps=Unmaps;
 C(MtkWaveRtOwnedDmaRelease(&Bound)==STATUS_INVALID_DEVICE_STATE&&Unmaps==BeforeUnmaps&&O.Users==1);
 C(MtkDmaAdapterClose(&O,Confirm,&Proof)==STATUS_INVALID_DEVICE_STATE);
 // Host-only recovery proof; no real hardware was configured in this test.
 C(MtkWaveRtDmaEndUse(&Bound.Mapping)==0);RaiseFree=true;
 C(MtkWaveRtOwnedDmaRelease(&Bound)==STATUS_INVALID_PARAMETER&&Unmaps==BeforeUnmaps+1&&O.Users==1&&B.Uses==1&&!Bound.Mapping.Mapped);
 Irql=0;RaiseFree=false;C(MtkWaveRtOwnedDmaRelease(&Bound)==0&&Unmaps==BeforeUnmaps+1&&!O.Users&&!B.Uses);
 C(MtkWaveRtOwnedDmaRelease(&Bound)==0);
 C(MtkDmaAdapterClose(&O,Confirm,&Proof)==0);C(M->Release()==0&&ParentOwner.Refs==1);
 unsigned PriorPuts=PutCalls;
 // Malformed provider table quarantines ownership, never silently leaks it.
 C(MtkWaveRtMiniport::Create(&ParentOwner,Provider,&M)==0);C(M->Init(nullptr,(PRESOURCELIST)&Fake[0],(PPORTWAVERT)&Fake[1])==0);
 Ops.PutDmaAdapter=nullptr;C(MtkDmaAdapterOpen(&O,M,Pdo)==STATUS_DEVICE_DATA_ERROR&&O.Adapter==&Adapter&&O.Closing&&PdoRefs==1);
 C(MtkDmaAdapterClose(&O,Confirm,&Proof)==STATUS_DEVICE_DATA_ERROR&&PutCalls==PriorPuts);
 Ops.PutDmaAdapter=Put;C(MtkDmaAdapterClose(&O,Confirm,&Proof)==0&&PutCalls==PriorPuts+1&&!PdoRefs);
 C(M->Release()==0&&ParentOwner.Refs==1);
 for(unsigned Malformed=0;Malformed<3;Malformed++){
  C(MtkWaveRtMiniport::Create(&ParentOwner,Provider,&M)==0);C(M->Init(nullptr,(PRESOURCELIST)&Fake[0],(PPORTWAVERT)&Fake[1])==0);
  if(Malformed==0)Adapter.Size=0;
  if(Malformed==1)Adapter.DmaOperations=nullptr;
  if(Malformed==2)Ops.Size=offsetof(DMA_OPERATIONS,PutDmaAdapter);
  C(MtkDmaAdapterOpen(&O,M,Pdo)==STATUS_DEVICE_DATA_ERROR&&O.Closing&&PdoRefs==1);
  unsigned Puts=PutCalls;C(MtkDmaAdapterClose(&O,Confirm,&Proof)==STATUS_DEVICE_DATA_ERROR&&PutCalls==Puts);
  // Fake provider repair only; no real damaged-table recovery promise.
  Adapter.Size=sizeof Adapter;Adapter.DmaOperations=&Ops;Ops.Size=sizeof Ops;
  C(MtkDmaAdapterClose(&O,Confirm,&Proof)==0&&PutCalls==Puts+1&&!PdoRefs);
  C(M->Release()==0&&ParentOwner.Refs==1);
 }
 printf("DMA adapter owner: %u checks; fake OS only\n",Checks);
}
