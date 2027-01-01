// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntifs.h>
#include "PortClsOwner.h"
#define T70_TRACE_DRIVER "MtkAudio"
#include "../Tools/T70DriverTrace.h"
#include "AudioCyclicStart.h"
#include "AudioHardware.h"
#include "../MtkSpm/PmicClientLifetime.h"

static MTK_PORTCLS_OWNER DriverOwner;
static MTK_AUDIO_CYCLIC_DEVICE *DeviceState(PDEVICE_OBJECT D){
 if(!D||!D->DeviceExtension)return nullptr;
 return (MTK_AUDIO_CYCLIC_DEVICE *)((unsigned char *)D->DeviceExtension+PORT_CLASS_DEVICE_EXTENSION_SIZE);
}
// Serialize this optional control with START/STOP/REMOVE publication. Never
// call PortCls or complete an IRP while holding the gate. Power and the
// speaker worker serialize separately with the request under OutputLock.
static KMUTEX SpeechGate;
static void PublishSpeech(MTK_AUDIO_CYCLIC_DEVICE *Slot,bool Publish){
 (void)KeWaitForSingleObject(&SpeechGate,Executive,KernelMode,FALSE,nullptr);
 Slot->SpeechPublished=Publish;
 (void)KeReleaseMutex(&SpeechGate,FALSE);
}
static bool SpeechAuthorized(PIRP I){
 // This control can power the physical microphone without a capture pin.
 // Accept only direct calls from an elevated, unimpersonated controller.
 if(I->RequestorMode!=UserMode||I->Tail.Overlay.Thread!=PsGetCurrentThread())return false;
 SECURITY_SUBJECT_CONTEXT Subject={};
 SeCaptureSubjectContext(&Subject);
 auto Token=SeQuerySubjectContextToken(&Subject);
 const bool Ok=!Subject.ClientToken&&Token&&SeTokenIsAdmin(Token)&&!SeTokenIsRestricted(Token);
 SeReleaseSubjectContext(&Subject);
 return Ok;
}
static NTSTATUS DispatchControl(PDEVICE_OBJECT D,PIRP I){
 auto Stack=IoGetCurrentIrpStackLocation(I);
 auto &Control=Stack->Parameters.DeviceIoControl;
 if(Control.IoControlCode!=IOCTL_MTK_SPEECH)return PcDispatchIrp(D,I);
 static_assert(sizeof(MTK_SPEECH_REQUEST)==16,"speech request ABI");
 NTSTATUS S=STATUS_INVALID_PARAMETER;
 auto Slot=DeviceState(D);
 if(KeGetCurrentIrql()==PASSIVE_LEVEL&&Slot&&Stack->FileObject&&
    Control.InputBufferLength==sizeof(MTK_SPEECH_REQUEST)&&!Control.OutputBufferLength&&
    I->AssociatedIrp.SystemBuffer){
  S=STATUS_ACCESS_DENIED;
  if(SpeechAuthorized(I)){
   const auto Request=*static_cast<const MTK_SPEECH_REQUEST *>(I->AssociatedIrp.SystemBuffer);
   (void)KeWaitForSingleObject(&SpeechGate,Executive,KernelMode,FALSE,nullptr);
   S=Slot->SpeechPublished&&!(Stack->FileObject->Flags&FO_CLEANUP_COMPLETE)?
    MtkAudioCyclicSpeech(Slot,Stack->FileObject,&Request):STATUS_DEVICE_NOT_READY;
   (void)KeReleaseMutex(&SpeechGate,FALSE);
  }
 }
 I->IoStatus.Status=S;I->IoStatus.Information=0;
 IoCompleteRequest(I,IO_NO_INCREMENT);
 return S;
}
static NTSTATUS DispatchFileEnd(PDEVICE_OBJECT D,PIRP I){
 auto File=IoGetCurrentIrpStackLocation(I)->FileObject;
 auto Slot=DeviceState(D);
 if(Slot&&File&&KeGetCurrentIrql()==PASSIVE_LEVEL){
  // CLEANUP ends speech on last handle close. CLOSE also covers a control
  // that was in flight when the last handle was closed.
  (void)KeWaitForSingleObject(&SpeechGate,Executive,KernelMode,FALSE,nullptr);
  if(Slot->SpeechPublished)(void)MtkAudioCyclicSpeech(Slot,File,nullptr);
  (void)KeReleaseMutex(&SpeechGate,FALSE);
 }
 return PcDispatchIrp(D,I);
}
static NTSTATUS DispatchPnp(PDEVICE_OBJECT D,PIRP I){
 if(!D||!I)return STATUS_INVALID_PARAMETER;
 void *Retired=nullptr;
 MTK_HFP_ADAPTER *HfpRetired=nullptr;
 auto Slot=DeviceState(D);auto Stack=IoGetCurrentIrpStackLocation(I);
 if(Slot&&Stack){
  if(Stack->MinorFunction==IRP_MN_QUERY_REMOVE_DEVICE||Stack->MinorFunction==IRP_MN_QUERY_STOP_DEVICE){
   // Only failed/unpublished starts exist today. No active playback is torn
   // down on a query; an active implementation needs cancel-remove handling.
   NTSTATUS S=MtkHfpAudioQueryStop(Slot->Hfp);
   if(S==STATUS_SUCCESS)S=MtkAudioCyclicQueryRelease(Slot);
   if(S!=STATUS_SUCCESS){
    // This request was not passed to PortCls or marked pending. Complete it
    // synchronously, not with PcCompleteIrp (which is for pending IRPs).
    I->IoStatus.Status=S;I->IoStatus.Information=0;
    IoCompleteRequest(I,IO_NO_INCREMENT);return S;
   }
  }else if(Stack->MinorFunction==IRP_MN_STOP_DEVICE){
   PublishSpeech(Slot,false);
   MtkAudioCyclicStopSpeech(Slot);
   MtkHfpAudioStop(&Slot->Hfp,FALSE);
  }else if(Stack->MinorFunction==IRP_MN_SURPRISE_REMOVAL){
   PublishSpeech(Slot,false);
   MtkHfpAudioStop(&Slot->Hfp,FALSE);
   (void)MtkAudioCyclicSurpriseRemove(Slot);
  }else if(Stack->MinorFunction==IRP_MN_REMOVE_DEVICE){
   PublishSpeech(Slot,false);
   MtkHfpAudioStop(&Slot->Hfp,TRUE);
   HfpRetired=Slot->Hfp;Slot->Hfp=nullptr;
   (void)MtkAudioCyclicRemove(Slot);
   if(Slot->Runtime)(void)MtkAudioCyclicRetire(Slot,&Retired);
   if(Slot->PmicAttached){MtkPmicClientDetach();Slot->PmicAttached=false;}
   // Final REMOVE is not vetoable. Transfer any retained runtime out of the
   // soon-to-be-deleted extension. A dedicated OS-pinned thread can finish
   // eligible CPU-only cleanup; failed hardware remains explicitly retained.
   // Neither path authorizes physical admission or fabricates a stopped DMA.
  }
 }
 // PortCls may delete D/extension here. Only the separately retained heap
 // token is touched afterwards; a returned PENDING status is not completion.
 NTSTATUS S=PcDispatchIrp(D,I);
 if(Retired)MtkAudioCyclicForwardReturned(Retired);
 if(HfpRetired)MtkHfpAudioRelease(HfpRetired);
 return S;
}
// A resource refusal leaves a start record like every later start stage.
static NTSTATUS Refuse(PDEVICE_OBJECT D,ULONG Location,ULONG Value){
 PDEVICE_OBJECT P=nullptr;
 if(PcGetPhysicalDeviceObject(D,&P)==STATUS_SUCCESS&&P){
  MTK_AUDIO_NOTES *N=MtkAudioNotesAcquire(D,P);
  MtkAudioRecordStart(N,MtkAudioStageResources,STATUS_DEVICE_DATA_ERROR,Location,Value);
  MtkAudioNotesRelease(N);
 }
 return STATUS_DEVICE_DATA_ERROR;
}
static NTSTATUS StartDevice(PDEVICE_OBJECT D,PIRP I,PRESOURCELIST R){
    T70_TRACE_ENTRY();
 if(!D||!I||!R||KeGetCurrentIrql()!=PASSIVE_LEVEL)return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
 // The project SSDT declares exactly one AFE memory range; do not select a
 // coincidental range from another device's resources.
 const ULONG Memory=R->NumberOfEntriesOfType(CmResourceTypeMemory);
 if(Memory!=1)return (NTSTATUS)T70_TRACE_RESULT(Refuse(D,MTK_AUDIO_RESOURCE_MEMORY,Memory));
 // Require the board's line interrupt before any allocation or mapping. Raw
 // Vector describes our ACPI GSI; translated Vector/Level are OS assignments,
 // not values to compare with that GSI or a guessed processor IRQL.
 const ULONG Interrupts=R->NumberOfEntriesOfType(CmResourceTypeInterrupt);
 if(Interrupts!=1)return (NTSTATUS)T70_TRACE_RESULT(Refuse(D,MTK_AUDIO_RESOURCE_INTERRUPT,Interrupts));
 auto RawIrq=R->FindUntranslatedEntry(CmResourceTypeInterrupt,0);
 auto Irq=R->FindTranslatedEntry(CmResourceTypeInterrupt,0);
 if(!RawIrq||!Irq||RawIrq->Type!=CmResourceTypeInterrupt||Irq->Type!=CmResourceTypeInterrupt||
    RawIrq->Flags!=CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE||
    Irq->Flags!=CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE||
    RawIrq->ShareDisposition!=CmResourceShareDeviceExclusive||
    Irq->ShareDisposition!=CmResourceShareDeviceExclusive||RawIrq->u.Interrupt.Vector!=266)
  return (NTSTATUS)T70_TRACE_RESULT(Refuse(D,MTK_AUDIO_RESOURCE_INTERRUPT_SHAPE,RawIrq&&RawIrq->Type==CmResourceTypeInterrupt?RawIrq->u.Interrupt.Vector:0));
 auto Slot=DeviceState(D);
 if(!Slot)return STATUS_INVALID_DEVICE_STATE;
 PublishSpeech(Slot,false);
 if(!Slot->PmicAttached){MtkPmicClientAttach(DriverOwner.Driver);Slot->PmicAttached=true;}
 const auto Status=MtkAudioCyclicStart(Slot,D,I,R);
 if(Status==STATUS_SUCCESS){
  (void)MtkHfpAudioStart(&Slot->Hfp,D);
  PublishSpeech(Slot,true);
 }
 return (NTSTATUS)T70_TRACE_RESULT(Status);
}
static NTSTATUS AddDevice(PDRIVER_OBJECT D,PDEVICE_OBJECT Pdo){
    T70_TRACE_ENTRY();
 if(!D||!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
 // PortCls counts each PcRegisterSubdevice, including both filters of
 // each capture endpoint. Reserve Wave + Topology for speaker, mic and FM.
 constexpr ULONG MaxSubdevices=2+2+2+MTK_HFP_MAX_SUBDEVICES;
 return (NTSTATUS)T70_TRACE_RESULT(PcAddAdapterDevice(D,Pdo,StartDevice,MaxSubdevices,PORT_CLASS_DEVICE_EXTENSION_SIZE+sizeof(MTK_AUDIO_CYCLIC_DEVICE)));
}
static void Unload(PDRIVER_OBJECT D){
    T70_TRACE_ENTRY();
 if(D==DriverOwner.Driver)(void)MtkPortClsFinishUnload(&DriverOwner);
    T70_TRACE_DONE();
}
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT D,PUNICODE_STRING R){
    T70_TRACE_ENTRY();
 MtkAudioNotesInitialize();
 NTSTATUS S=MtkPortClsInitialize(&DriverOwner,D,R,AddDevice,Unload);
 if(S==STATUS_SUCCESS){
  KeInitializeMutex(&SpeechGate,0);
  D->MajorFunction[IRP_MJ_PNP]=DispatchPnp;
  D->MajorFunction[IRP_MJ_DEVICE_CONTROL]=DispatchControl;
  D->MajorFunction[IRP_MJ_CLEANUP]=DispatchFileEnd;
  D->MajorFunction[IRP_MJ_CLOSE]=DispatchFileEnd;
 }
 return (NTSTATUS)T70_TRACE_RESULT(S);
}

#undef T70_TRACE_DRIVER
