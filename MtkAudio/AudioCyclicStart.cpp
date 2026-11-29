// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioCyclicStart.h"
#include "AudioDomainOwner.h"
#include "AudioExportOwner.h"
#include "AudioEndpoint.h"
#include "WaveCyclicFactory.h"
#include "AudioHardware.h"
#include <string.h>
extern "C" {
#include "AfeBringup.h"
}
static constexpr ULONG Tag=0x53433741;
// The runtime is also the adapter's PortCls IAdapterPowerManagement object.
static const GUID AdapterPowerId={0x793417d0,0x35fe,0x11d1,{0xad,0x08,0x00,0xa0,0xc9,0x0a,0xb1,0xb0}};
class Runtime final:public IAdapterPowerManagement {
 LONG Refs=2; // slot/retirement token + pre-created system thread
 KSPIN_LOCK RefLock;
 KEVENT Changed;
 enum {Live,RetireAwait,RetireCpu,ExitWait,Quarantined};
 LONG Mode=Live;
 bool CpuEligible=false;
 NTSTATUS RetirementStatus=STATUS_SUCCESS;
 static void Thread(void *);
 NTSTATUS CleanupCpu();
 void RequestExit(){KIRQL Q;KeAcquireSpinLock(&RefLock,&Q);Mode=ExitWait;KeSetEvent(&Changed,IO_NO_INCREMENT,FALSE);KeReleaseSpinLock(&RefLock,Q);}
 static void *operator new(size_t,void *P) noexcept{return P;}
 Runtime()=default;
 ~Runtime()=default;
public:
 T70_AUDIO_DOMAIN_OWNER Domain;
 T70_AUDIO_EXPORT_OWNER Exports={};
 T70_WAVECYCLIC_BOARD Board={};
 T70_WAVECYCLIC_FACTORY Factory={};
 T70_AUDIO_ENDPOINT Endpoint={};
 PDEVICE_OBJECT Device=nullptr,Pdo=nullptr;
 // Both AW88261 targets and their framework parent: configured (powered down,
 // muted) during Start, powered only between RUN and PAUSE/STOP, and only when
 // the optional aw882xx_acf.bin profile was applied (otherwise silent).
 T70_AUDIO_AMPLIFIERS *Amplifiers=nullptr;
 bool SpeakerOn=false,Recorded=false;
 // Adapter power. PortCls serializes its PASSIVE power callbacks; flags shared
 // with the stream path are interlocked. A D0 after Dx may follow a power loss
 // (Fast Startup and hibernate resume reset the SoC; UEFI AudioPowerDxe runs
 // again): the AFE registers and both amplifiers are back at reset values.
 DEVICE_POWER_STATE PowerState=PowerDeviceD0;
 bool PowerRegistered=false;
 volatile LONG RestorePending=0;  // next PAUSE->RUN re-applies amplifiers/DL1
 volatile LONG PlatformLost=0;    // last D0 check or AFE power-on failed
 volatile LONG ResumeNotePending=0;
 ULONG ResumeStage=0,ResumeLocation=0,ResumeValue=0;NTSTATUS ResumeStatus=STATUS_SUCCESS;
 void ReleaseAmplifiers(){
  // Closes the WDF children before PortCls can delete the FDO. Powers both
  // amplifiers down first if a stream left them up.
  if(Amplifiers){auto A=Amplifiers;Amplifiers=nullptr;T70AudioAmplifiersClose(A);}
 }
 // Start-time failure record; a later generic board failure does not overwrite it.
 void Record(ULONG Stage,NTSTATUS S,ULONG Location,ULONG Value){
  Recorded=true;T70AudioRecordStart(Pdo,Stage,S,Location,Value);
 }
 // Run-time (stream) failure record.
 void Note(ULONG Stage,NTSTATUS S,ULONG Location,ULONG Value){T70AudioRecordStart(Pdo,Stage,S,Location,Value);}
 static NTSTATUS Create(PDEVICE_OBJECT Device,Runtime **Out){
  void *P=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(Runtime),Tag);if(!P)return STATUS_INSUFFICIENT_RESOURCES;
  auto O=new(P) Runtime;O->Device=Device;
  KeInitializeSpinLock(&O->RefLock);KeInitializeEvent(&O->Changed,NotificationEvent,FALSE);
  OBJECT_ATTRIBUTES A;InitializeObjectAttributes(&A,nullptr,OBJ_KERNEL_HANDLE,nullptr,nullptr);
  HANDLE H=nullptr;NTSTATUS S=IoCreateSystemThread(Device,&H,THREAD_ALL_ACCESS,&A,nullptr,nullptr,Thread,O);
  if(S!=STATUS_SUCCESS){O->~Runtime();ExFreePoolWithTag(O,Tag);return NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;}
  // Valid kernel handle from successful creation; OS pins Device/code until
  // Thread returns, independently of our COM refs and the domain claim.
  (void)ZwClose(H);*Out=O;return STATUS_SUCCESS;
 }
 STDMETHODIMP_(ULONG) AddRef()override{KIRQL Q;KeAcquireSpinLock(&RefLock,&Q);LONG N=++Refs;KeReleaseSpinLock(&RefLock,Q);return (ULONG)N;}
 STDMETHODIMP_(ULONG) Release()override{
  KIRQL Q;KeAcquireSpinLock(&RefLock,&Q);LONG N=--Refs;
  // Signal before dropping the lock: final worker inspection cannot free the
  // event while this release is still using it. Thread owns the last reference.
  KeSetEvent(&Changed,IO_NO_INCREMENT,FALSE);KeReleaseSpinLock(&RefLock,Q);return (ULONG)N;
 }
 void ReleaseSlot(){RequestExit();Release();}
 static NTSTATUS Retire(T70_AUDIO_CYCLIC_DEVICE *,void **);
 static void Forwarded(void *);
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID I,void **Out)override{
  static const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
  if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
  if(!memcmp(&I,&Unknown,sizeof I))*Out=static_cast<IUnknown *>(this);
  else if(!memcmp(&I,&AdapterPowerId,sizeof I))*Out=static_cast<IAdapterPowerManagement *>(this);
  else return STATUS_NOINTERFACE;
  AddRef();return STATUS_SUCCESS;
 }
 // PortCls adapter power callbacks (PASSIVE). Only a D0 entered from D1-D3
 // does anything: see Resume. Lower states leave the hardware alone (PortCls
 // has paused the streams; the amplifiers are already down after PAUSE).
 STDMETHODIMP_(void) PowerChangeState(POWER_STATE New)override{
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DEVICE_POWER_STATE Next=New.DeviceState,Previous=PowerState;
  if(Next<PowerDeviceD0||Next>PowerDeviceD3)return;
  PowerState=Next;
  if(Next==PowerDeviceD0&&Previous!=PowerDeviceD0)Resume();
 }
 STDMETHODIMP_(NTSTATUS) QueryPowerChangeState(POWER_STATE)override{return STATUS_SUCCESS;}
 STDMETHODIMP_(NTSTATUS) QueryDeviceCapabilities(PDEVICE_CAPABILITIES)override{return STATUS_SUCCESS;}
 void ResumeFailed(ULONG Stage,NTSTATUS S,ULONG Location,ULONG Value){
  ResumeStage=Stage;ResumeStatus=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;ResumeLocation=Location;ResumeValue=Value;
  InterlockedExchange(&PlatformLost,1);InterlockedExchange(&ResumeNotePending,1);
 }
 // Power path: read-only platform check, then the AFE register gate and the
 // AFE-internal power-on (StartDevice's PowerOn) under the IRQ lock. Domain,
 // bus or bus-clock failures close the gate: no AFE register is touched until
 // a later D0 passes the check. Any failure refuses streams. I2C (amplifier
 // profile) and the stopped DL1 registers are restored by the next PAUSE->RUN,
 // outside the power IRP: no file, registry or bus-driver request here.
 void Resume(){
  auto &B=Board;
  InterlockedExchange(&RestorePending,1);
  if(!B.Started||!B.Powered||!B.Lease||!B.Mapping.Mapping.VirtualBase)return;
  T70_AUDIO_PLATFORM_RESULT P={};
  NTSTATUS S=T70AudioPlatformVerify(&P);
  if(S!=STATUS_SUCCESS){
   if(P.Code<T70AudioPlatformApll2Off)InterlockedExchange(&B.Mapping.Mapping.AccessClosed,1);
   ResumeFailed(T70AudioStageResumePlatform,S,((ULONG)P.Code<<24)|(P.Region<<16)|P.Offset,P.Value);return;
  }
  InterlockedExchange(&B.Mapping.Mapping.AccessClosed,0);
  struct Work {T70_AFE_FORMAT_IO Io;T70_AFE_BRINGUP_RESULT Result;};
  Work W={{&B.Mapping.Mapping,T70AfeMappedRead32,T70AfeMappedWrite32},{}};
  S=T70AfeIrqRecoveryExecute(&B.Irq,[](void *V)->NTSTATUS{
   auto W=static_cast<Work *>(V);W->Result=T70AfePowerOn(&W->Io);return BringupStatus(W->Result);
  },&W);
  if(S!=STATUS_SUCCESS){ResumeFailed(T70AudioStageResumeAfePower,S,W.Result.Offset,W.Result.Value);return;}
  InterlockedExchange(&PlatformLost,0);
 }
 // Stream path half of the restore (PASSIVE, PAUSE->RUN before the I2S3
 // clocks): amplifier profile/stop state, then the current stream's stopped
 // DL1 registers. Pending is re-armed on failure so the next RUN retries.
 NTSTATUS Restore(){
  InterlockedExchange(&RestorePending,0);
  T70_AUDIO_AMP_RESULT Amp={};
  NTSTATUS S=T70AudioAmplifiersRestore(Amplifiers,&Amp);
  if(S!=STATUS_SUCCESS){InterlockedExchange(&RestorePending,1);Note(Amp.Stage,S,Amp.Channel,Amp.Detail);return S;}
  if(Factory.Stream){
   S=Factory.Stream->RestoreDl1();
   if(S!=STATUS_SUCCESS){InterlockedExchange(&RestorePending,1);Note(T70AudioStageSpeaker,S,1,0);return S;}
  }
  return STATUS_SUCCESS;
 }
 static NTSTATUS Claim(void *C){auto O=(Runtime *)C;return T70AudioDomainAcquire(&O->Domain,O->Device,O->Pdo);}
 static NTSTATUS Unclaim(void *C){return T70AudioDomainRelease(&((Runtime *)C)->Domain);}
 static NTSTATUS PauseService(void *C){return T70AudioExportPauseServices(&((Runtime *)C)->Exports);}
 static NTSTATUS ResumeService(void *C){return T70AudioExportResumeServices(&((Runtime *)C)->Exports);}
 static NTSTATUS DrainService(void *C){return T70AudioExportDrainServices(&((Runtime *)C)->Exports);}
 static NTSTATUS Drain(void *C){return T70AudioExportDrain(&((Runtime *)C)->Exports);}
 static NTSTATUS Detach(void *C){
  auto O=(Runtime *)C;
  NTSTATUS S=T70WaveCyclicFactoryClose(&O->Factory);
  return S==STATUS_SUCCESS?Drain(C):S;
 }
 static NTSTATUS Publish(void *C,PMINIPORTWAVECYCLICSTREAM S,PDMACHANNEL D,PSERVICEGROUP G,
   PMINIPORTWAVECYCLICSTREAM *OS,PDMACHANNEL *OD,PSERVICEGROUP *OG){
  auto O=(Runtime *)C;return T70AudioExportWrap(&O->Exports,O,S,D,G,OS,OD,OG);
 }
 // Board AccessReady: runs after the software domain claim, before ANY AFE
 // mapping. Validates the two I2C connections (no I/O), proves the stock
 // power/clock/pinmux state read-only, then opens both amplifiers (profile 0
 // applied when aw882xx_acf.bin is staged, otherwise held powered down).
 static NTSTATUS StartAccessReady(void *C){
  auto O=static_cast<Runtime *>(C);
  auto R=O->Board.Resources;
  if(!R||R->NumberOfEntriesOfType(CmResourceTypeConnection)!=2){
   O->Record(T70AudioStageResources,STATUS_DEVICE_NOT_READY,0,0);return STATUS_DEVICE_NOT_READY;
  }
  const CM_PARTIAL_RESOURCE_DESCRIPTOR *Connections[2]={};
  for(unsigned Channel=0;Channel<2;Channel++){
   auto Raw=R->FindUntranslatedEntry(CmResourceTypeConnection,Channel);
   auto Translated=R->FindTranslatedEntry(CmResourceTypeConnection,Channel);
   if(!Raw||!Translated||Raw->Type!=CmResourceTypeConnection||
      Translated->Type!=CmResourceTypeConnection||
      Raw->u.Connection.Class!=CM_RESOURCE_CONNECTION_CLASS_SERIAL||
      Raw->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C||
      Raw->u.Connection.IdLowPart!=Translated->u.Connection.IdLowPart||
      Raw->u.Connection.IdHighPart!=Translated->u.Connection.IdHighPart){
    O->Record(T70AudioStageResources,STATUS_DEVICE_DATA_ERROR,Channel,0);return STATUS_DEVICE_DATA_ERROR;
   }
   // AFE0.AMPS declares 0x34, then 0x35; the target open checks each address.
   Connections[Channel]=Translated;
  }
  T70_AUDIO_PLATFORM_RESULT Platform={};
  NTSTATUS S=T70AudioPlatformVerify(&Platform);
  if(S!=STATUS_SUCCESS){
   S=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
   O->Record(T70AudioStagePlatform,S,((ULONG)Platform.Code<<24)|(Platform.Region<<16)|Platform.Offset,Platform.Value);
   return S;
  }
  if(O->Amplifiers)return STATUS_INVALID_DEVICE_STATE;
  T70_AUDIO_AMP_RESULT Amp={};
  S=T70AudioAmplifiersOpen(O->Device,O->Pdo,Connections[0],Connections[1],&O->Amplifiers,&Amp);
  if(S!=STATUS_SUCCESS){
   O->Amplifiers=nullptr;S=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
   O->Record(Amp.Stage,S,Amp.Channel,Amp.Detail);return S;
  }
  return STATUS_SUCCESS;
 }
 static void Stall(void *,uint32_t Microseconds){KeStallExecutionProcessor(Microseconds);}
 static NTSTATUS BringupStatus(const T70_AFE_BRINGUP_RESULT &R){
  return R.Completed?STATUS_SUCCESS:(R.Status<0?(NTSTATUS)R.Status:STATUS_DEVICE_NOT_READY);
 }
 // Board PowerOn/PowerOff: AFE-internal clocks and AFE_ON on our own mapping,
 // only reachable after StartAccessReady proved the external prerequisites.
 static NTSTATUS PowerOn(void *C,T70_AFE_MAPPED_IO *M){
  auto O=static_cast<Runtime *>(C);
  T70_AFE_FORMAT_IO Io={M,T70AfeMappedRead32,T70AfeMappedWrite32};
  auto R=T70AfePowerOn(&Io);NTSTATUS S=BringupStatus(R);
  if(S!=STATUS_SUCCESS)O->Record(T70AudioStageAfePower,S,R.Offset,R.Value);
  return S;
 }
 static NTSTATUS PowerOff(void *C,T70_AFE_MAPPED_IO *M){
  auto O=static_cast<Runtime *>(C);
  O->SpeakerOn=false; // streams are detached; AFE_ON off also stops I2S3
  T70_AFE_FORMAT_IO Io={M,T70AfeMappedRead32,T70AfeMappedWrite32};
  return BringupStatus(T70AfePowerOff(&Io,Stall,nullptr));
 }
 // Stream platform contract (WaveCyclicFactory/Stream). All at PASSIVE.
 static NTSTATUS StreamAccess(void *C){
  auto O=static_cast<Runtime *>(C);
  if(!O->Amplifiers||!O->Board.Powered||!O->Board.Lease)return STATUS_DEVICE_NOT_READY;
  if(InterlockedCompareExchange(&O->PlatformLost,0,0)){
   // Record the resume failure here, outside the power path.
   if(InterlockedExchange(&O->ResumeNotePending,0))
    O->Note(O->ResumeStage,O->ResumeStatus,O->ResumeLocation,O->ResumeValue);
   return STATUS_DEVICE_NOT_READY;
  }
  // Both AW88261 register profiles encode 48 kHz I2S; I2S3 runs from APLL2.
  if(O->Factory.Rate!=48000||(O->Factory.Channels!=1&&O->Factory.Channels!=2))return STATUS_NOT_SUPPORTED;
  return STATUS_SUCCESS;
 }
 struct SpeakerWork {T70_AFE_FORMAT_IO Io;ULONG Rate;bool Enable;T70_AFE_BRINGUP_RESULT Result;};
 static NTSTATUS SpeakerAfe(Runtime *O,bool Enable){
  SpeakerWork W={{&O->Board.Mapping.Mapping,T70AfeMappedRead32,T70AfeMappedWrite32},O->Factory.Rate,Enable,{}};
  // Serialized with the ISR and refused after an IRQ fault or removal.
  return T70AfeIrqRecoveryExecute(&O->Board.Irq,[](void *V)->NTSTATUS{
   auto W=static_cast<SpeakerWork *>(V);
   W->Result=W->Enable?T70AfeSpeakerEnable(&W->Io,W->Rate):T70AfeSpeakerDisable(&W->Io);
   return BringupStatus(W->Result);
  },&W);
 }
 static NTSTATUS SpeakerOff(Runtime *O,bool IgnoreAmplifier){
  if(!O->SpeakerOn)return STATUS_SUCCESS;
  NTSTATUS A=O->Amplifiers?T70AudioAmplifiersPowerDown(O->Amplifiers):STATUS_SUCCESS;
  NTSTATUS S=SpeakerAfe(O,false);
  if(S!=STATUS_SUCCESS)return S;
  O->SpeakerOn=false;
  return IgnoreAmplifier?STATUS_SUCCESS:A;
 }
 // PAUSE->RUN, before the DL1 memif/IRQ0 start: I2S3 clocks first, because
 // the amplifiers lock their PLL to BCLK, then amplifier power-up/unmute.
 static NTSTATUS StreamReady(void *C){
  auto O=static_cast<Runtime *>(C);
  NTSTATUS S=StreamAccess(C);if(S!=STATUS_SUCCESS)return S;
  if(O->SpeakerOn)return STATUS_SUCCESS;
  if(InterlockedCompareExchange(&O->RestorePending,0,0)){S=O->Restore();if(S!=STATUS_SUCCESS)return S;}
  S=SpeakerAfe(O,true);
  if(S!=STATUS_SUCCESS){
   (void)SpeakerAfe(O,false);
   O->Note(T70AudioStageSpeaker,S,0,0);return S;
  }
  O->SpeakerOn=true;
  T70_AUDIO_AMP_RESULT Amp={};
  S=T70AudioAmplifiersPowerUp(O->Amplifiers,&Amp);
  if(S!=STATUS_SUCCESS){
   // PowerUp already left both amplifiers down; stop the clocks again.
   if(SpeakerAfe(O,false)==STATUS_SUCCESS)O->SpeakerOn=false;
   O->Note(Amp.Stage,S,Amp.Channel,Amp.Detail);return S;
  }
  return STATUS_SUCCESS;
 }
 static NTSTATUS StreamPrepare(void *C){
  auto O=static_cast<Runtime *>(C);
  return O->SpeakerOn?STATUS_DEVICE_NOT_READY:StreamAccess(C);
 }
 // After stock DL1 STOP (RUN->PAUSE): mute/power down, then stop I2S3.
 static NTSTATUS StreamStopped(void *C){return SpeakerOff(static_cast<Runtime *>(C),false);}
 // Stream close after stock STOP: an amplifier I2C error must not keep the
 // stream (and the device) from being released once the clocks are off.
 static NTSTATUS StreamRemove(void *C){return SpeakerOff(static_cast<Runtime *>(C),true);}
};
NTSTATUS T70AudioCyclicRelease(T70_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 auto O=(Runtime *)Slot->Runtime;if(!O){Slot->CleanupStatus=STATUS_SUCCESS;return STATUS_SUCCESS;}
 // No PortCls power callback may reach a board that is being closed. Even if
 // PortCls kept a reference, Resume does nothing once Started is cleared.
 if(O->PowerRegistered){(void)PcUnregisterAdapterPowerManagement(O->Device);O->PowerRegistered=false;}
 // NewStream may still be preparing a provider object before it publishes
 // any export proxy. Drain that admission before touching Factory/board state.
 NTSTATUS Admission=O->Board.Port.Miniport?O->Board.Port.Miniport->QuiesceCalls():STATUS_SUCCESS;
 if(Admission!=STATUS_SUCCESS){Slot->CleanupStatus=Admission;return Admission;}
 // Stop new device-facing proxy work before the stock STOP/rundown path.
 // This does not claim that opaque PortCls service callbacks have drained.
 Admission=T70AudioExportQuiesce(&O->Exports);
 if(Admission!=STATUS_SUCCESS){Slot->CleanupStatus=Admission;return Admission;}
 O->Board.Started=false;
 NTSTATUS S=T70AudioEndpointWithdraw(&O->Endpoint);
 if(S==STATUS_SUCCESS)S=T70WaveCyclicBoardClose(&O->Board);
 if(S==STATUS_SUCCESS)S=T70AudioEndpointClose(&O->Endpoint);
 if(S!=STATUS_SUCCESS&&NT_SUCCESS(S))S=STATUS_DEVICE_NOT_READY;
 Slot->CleanupStatus=S;
 if(S!=STATUS_SUCCESS)return S; // initial ref and retry handle stay in FDO
 O->ReleaseAmplifiers();
 Slot->Runtime=nullptr;O->ReleaseSlot();return STATUS_SUCCESS;
}
static bool ActiveRuntime(Runtime *O){
 auto &B=O->Board;
 return B.Started||B.Powered||O->SpeakerOn||B.Mapping.Mapping.VirtualBase||B.Lease||B.Irq.Initialized||
  O->Factory.Stream||O->Factory.Buffer.Channel||O->Factory.Published||
  O->Endpoint.Registered||O->Endpoint.Connected||B.Port.Registered;
}
NTSTATUS T70AudioCyclicQueryRelease(T70_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 auto O=(Runtime *)Slot->Runtime;
 // QUERY may be cancelled by another device. Never irreversibly unregister,
 // stop a live stream or close admission until restart/cancel is implemented.
 if(O&&ActiveRuntime(O))return STATUS_DEVICE_NOT_READY;
 return T70AudioCyclicRelease(Slot);
}
NTSTATUS T70AudioCyclicSurpriseRemove(T70_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 Slot->Removing=true;Slot->SurpriseRemoved=true;auto O=(Runtime *)Slot->Runtime;
 if(!O)return STATUS_SUCCESS;
 O->Board.Started=false;O->Factory.Closing=true;
 if(O->Board.Irq.Initialized){
  NTSTATUS S=T70AfeIrqRecoverySurpriseRemove(&O->Board.Irq,Runtime::DrainService,O);
  if(S!=STATUS_SUCCESS){Slot->CleanupStatus=S;return S;}
 }
 // Disconnect is not proof of DMA completion. Never use normal MMIO Close or
 // free a buffer still referenced by hardware. Production admission remains
 // sealed until bus quiescence plus final REMOVE/unload ownership is supplied.
 if(ActiveRuntime(O)){Slot->CleanupStatus=STATUS_DEVICE_NOT_READY;return Slot->CleanupStatus;}
 return T70AudioCyclicRemoveUnpublished(Slot);
}
NTSTATUS T70AudioCyclicRemove(T70_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 Slot->Removing=true;
 if(!Slot->SurpriseRemoved){
  NTSTATUS S=T70AudioCyclicRelease(Slot);
  if(S==STATUS_SUCCESS)return S;
  if(Slot->Runtime&&ActiveRuntime((Runtime *)Slot->Runtime))return S;
 }
 // Retained active state must not be force-freed on failure. The current
 // AccessReady gate stays sealed until asynchronous final-remove ownership is
 // available for a failed STOP or references that outlive this dispatch.
 return T70AudioCyclicRemoveUnpublished(Slot);
}
NTSTATUS T70AudioCyclicRemoveUnpublished(T70_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 Slot->Removing=true;
 auto Existing=(Runtime *)Slot->Runtime;
 if(Existing&&ActiveRuntime(Existing)){Slot->CleanupStatus=STATUS_DEVICE_NOT_READY;return Slot->CleanupStatus;}
 NTSTATUS S=T70AudioCyclicRelease(Slot);if(S==STATUS_SUCCESS)return S;
 auto O=(Runtime *)Slot->Runtime;if(!O)return S;
 auto &B=O->Board;
 // AccessReady is sealed to reject. Confirm the exact absence of anything that
 // could need device access, notification drainage or asynchronous teardown.
 if(O->Endpoint.Port||O->Endpoint.Miniport||O->Endpoint.Registered||O->Endpoint.Connected||
    O->Endpoint.Unregister||O->Endpoint.Unlink||B.Mapping.Mapping.VirtualBase||B.Lease||B.Irq.Initialized||B.Port.Port||
    B.Port.Miniport||B.Port.Registered||B.Port.Unregister||B.BeforeIrqClose||O->Factory.Stream||O->Factory.Buffer.Channel||
    O->Factory.Published||T70AudioExportDrain(&O->Exports)!=STATUS_SUCCESS)return S;
 // No hardware resource exists. A retained failed-start owner can release the
 // actual software claim/references directly; do not fail/veto final REMOVE.
 S=T70AudioDomainRelease(&O->Domain);if(S!=STATUS_SUCCESS)return S;
 B.DomainHeld=false;
 if(B.Resources){auto R=B.Resources;B.Resources=nullptr;R->Release();}
 if(B.Parent){auto P=B.Parent;B.Parent=nullptr;P->Release();}
 O->ReleaseAmplifiers();
 Slot->Runtime=nullptr;Slot->CleanupStatus=STATUS_SUCCESS;O->ReleaseSlot();return STATUS_SUCCESS;
}
NTSTATUS T70AudioCyclicStart(T70_AUDIO_CYCLIC_DEVICE *Slot,PDEVICE_OBJECT D,PIRP I,PRESOURCELIST R){
 if(!Slot||!D||!I||!R||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 if(Slot->Removing)return STATUS_INVALID_DEVICE_STATE;
 NTSTATUS S=T70AudioCyclicRelease(Slot);if(S!=STATUS_SUCCESS)return S;
 PDEVICE_OBJECT P=nullptr;S=PcGetPhysicalDeviceObject(D,&P);
 if(S!=STATUS_SUCCESS)return NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
 if(!P)return STATUS_NO_SUCH_DEVICE;
 Runtime *O=nullptr;S=Runtime::Create(D,&O);if(S!=STATUS_SUCCESS)return S;
 Slot->Runtime=O; // transfer the initial ref BEFORE any fallible board step
 O->Device=D;O->Pdo=P;O->Factory.Board=&O->Board;
 O->Factory.Contract={O,Runtime::StreamAccess,Runtime::StreamRemove,
   Runtime::StreamPrepare,Runtime::StreamReady,Runtime::StreamStopped,
   Runtime::Drain,Runtime::Publish,Runtime::PauseService,Runtime::ResumeService};
 T70_WAVECYCLIC_BOARD_CONTRACT C={O,Runtime::Claim,Runtime::Unclaim,
   Runtime::DrainService,Runtime::Detach,Runtime::StartAccessReady,
   Runtime::PowerOn,Runtime::PowerOff};
 S=T70WaveCyclicBoardOpen(&O->Board,D,P,I,O,O,R,T70WaveCyclicFactoryProvider(&O->Factory),C);
 if(S!=STATUS_SUCCESS&&!O->Recorded)O->Record(T70AudioStageBoard,NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S,0,0);
 if(S==STATUS_SUCCESS){
  S=T70AudioEndpointOpen(&O->Endpoint,D,I,O,R,&O->Board.Port);
  if(S==STATUS_SUCCESS){ // slot owns runtime
   ULONG Value=T70AudioAmplifiersProfiled(O->Amplifiers)?T70_AUDIO_AMP_PROFILE_APPLIED:T70_AUDIO_AMP_PROFILE_ABSENT;
   // Adapter power callbacks restore the hardware after Fast Startup or
   // hibernate. A refusal is recorded but does not fail a working Start.
   NTSTATUS Power=PcRegisterAdapterPowerManagement(static_cast<IAdapterPowerManagement *>(O),D);
   if(Power==STATUS_SUCCESS)O->PowerRegistered=true;else Value|=T70_AUDIO_START_NO_POWER_RESTORE;
   O->Record(T70AudioStageStarted,STATUS_SUCCESS,Power==STATUS_SUCCESS?0:(ULONG)Power,Value);
   return STATUS_SUCCESS;
  }
  O->Record(T70AudioStageEndpoint,NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S,0,0);
 }
 // Failed admission. Cleanup failure remains reachable from this FDO slot and
 // can be retried by Start/query-remove/remove.
 NTSTATUS Cleanup=T70AudioCyclicRelease(Slot);
 return Cleanup==STATUS_SUCCESS?S:Cleanup;
}

// Called only after the original board close reached post-IRQ export waiting.
// No registration APIs, device-extension access, MMIO or hardware retry here.
NTSTATUS Runtime::CleanupCpu(){
 NTSTATUS S=Detach(this);if(S!=STATUS_SUCCESS)return S;
 auto &P=Board.Port;
 if(P.Miniport){S=P.Miniport->Close([](void *)->NTSTATUS{return STATUS_SUCCESS;},nullptr);if(S)return S;}
 auto PU=P.Unregister;auto PP=P.Port;auto PM=P.Miniport;
 P.Unregister=nullptr;P.Port=nullptr;P.Miniport=nullptr;P.Initialized=false;P.OpenDevice=nullptr;
 if(PU)PU->Release();if(PP)PP->Release();if(PM)PM->Release();
 if(Endpoint.Miniport){S=Endpoint.Miniport->Close();if(S)return S;}
 auto EU=Endpoint.Unlink;auto ER=Endpoint.Unregister;auto EP=Endpoint.Port;auto EM=Endpoint.Miniport;
 Endpoint.Unlink=nullptr;Endpoint.Unregister=nullptr;Endpoint.Port=nullptr;Endpoint.Miniport=nullptr;
 Endpoint.Device=nullptr;Endpoint.Wave=nullptr;
 if(EU)EU->Release();if(ER)ER->Release();if(EP)EP->Release();if(EM)EM->Release();
 // The mapping/domain were already released before forwarding REMOVE.
 if(Board.Lease||Board.Mapping.Mapping.VirtualBase||Board.DomainHeld)return STATUS_INVALID_DEVICE_STATE;
 if(Board.Resources){auto R=Board.Resources;Board.Resources=nullptr;R->Release();}
 if(Board.Parent){auto P=Board.Parent;Board.Parent=nullptr;P->Release();}
 return STATUS_SUCCESS;
}
void Runtime::Thread(void *Context){
 auto O=static_cast<Runtime *>(Context);
 for(;;){
  KIRQL Q;KeAcquireSpinLock(&O->RefLock,&Q);KeClearEvent(&O->Changed);
  LONG State=O->Mode;
  if(State==ExitWait&&O->Refs==1){O->Refs=0;KeReleaseSpinLock(&O->RefLock,Q);
   O->~Runtime();ExFreePoolWithTag(O,Tag);return; // OS releases its device/code pin after return
  }
  KeReleaseSpinLock(&O->RefLock,Q);
  if(State==RetireCpu){
   // Every exported proxy contributes a Parent ref; its final Release wakes us.
   LONG Gate=InterlockedCompareExchange(&O->Exports.Gate,0,0);
   if((Gate&0x3fffffff)==0){
    NTSTATUS S=O->CleanupCpu();
    KeAcquireSpinLock(&O->RefLock,&Q);O->RetirementStatus=S;
    if(S==STATUS_SUCCESS)O->Mode=ExitWait;
    else if(S!=STATUS_DEVICE_NOT_READY)O->Mode=Quarantined;
    // NOT_READY is CPU-only rundown, not an uncertain hardware failure.
    // Keep any release notification raised during CleanupCpu, but do not
    // self-signal/retry: the remaining admitted method's Parent Release wakes us.
    if(S==STATUS_SUCCESS)KeSetEvent(&O->Changed,IO_NO_INCREMENT,FALSE);
    KeReleaseSpinLock(&O->RefLock,Q);
   }
  }
  // A dedicated OS-pinned thread, not a system worker-pool thread. Quarantine
  // waits without automatic retries or resource release after uncertain STOP.
  (void)KeWaitForSingleObject(&O->Changed,Executive,KernelMode,FALSE,nullptr);
 }
}
NTSTATUS Runtime::Retire(T70_AUDIO_CYCLIC_DEVICE *Slot,void **Token){
 if(!Slot||!Token||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 *Token=nullptr;auto O=static_cast<Runtime *>(Slot->Runtime);if(!O)return STATUS_SUCCESS;
 Slot->Removing=true;
 if(O->PowerRegistered){(void)PcUnregisterAdapterPowerManagement(O->Device);O->PowerRegistered=false;}
 // Amplifier targets are children of a framework parent on this FDO. Delete
 // them before PortCls can delete the FDO; never defer this to the CPU worker.
 O->ReleaseAmplifiers();
 auto &B=O->Board;
 NTSTATUS Calls=B.Port.Miniport?B.Port.Miniport->QuiesceCalls():STATUS_SUCCESS;
 if(Calls!=STATUS_SUCCESS)Slot->CleanupStatus=Calls;
 bool Eligible=Calls==STATUS_SUCCESS&&!Slot->SurpriseRemoved&&O->Factory.Closing&&!B.BeforeIrqClose&&!B.Started&&
  (!B.Irq.Initialized||B.Irq.Closed)&&!B.Irq.Owner.Interrupt&&!B.Irq.Work&&!B.Irq.Owner.ConnectionUnknown&&
  !O->Endpoint.Connected&&!O->Endpoint.Registered&&!B.Port.Registered&&
  O->Endpoint.Closing&&B.Port.PublicationClosed&&
  T70AudioExportQuiesce(&O->Exports)==STATUS_SUCCESS&&
  T70AudioExportDrainServices(&O->Exports)==STATUS_SUCCESS;
 // Finish device-resource teardown before the final REMOVE is forwarded. The
 // pre-created thread's OS reference remains; no new device reference is taken.
 if(Eligible){
  NTSTATUS S=STATUS_SUCCESS;
  if(B.Powered){S=PowerOff(O,&B.Mapping.Mapping);if(S==STATUS_SUCCESS)B.Powered=false;}
  if(S==STATUS_SUCCESS&&B.Lease){S=T70AfeMappingEnd(&B.Mapping);if(S==STATUS_SUCCESS)B.Lease=false;}
  if(S==STATUS_SUCCESS)S=T70AfeMappingRelease(&B.Mapping);
  if(S==STATUS_SUCCESS&&B.DomainHeld){S=T70AudioDomainRelease(&O->Domain);if(S==STATUS_SUCCESS)B.DomainHeld=false;}
  if(S!=STATUS_SUCCESS){Eligible=false;Slot->CleanupStatus=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;}
 }
 KIRQL Q;KeAcquireSpinLock(&O->RefLock,&Q);
 // A valid serialized slot normally has Live mode. On unexpected state do
 // not leave the only handle in an extension about to disappear: transfer it
 // into quarantined retirement, without retrying cleanup or claiming success.
 if(O->Mode!=Live){Eligible=false;Slot->CleanupStatus=STATUS_INVALID_DEVICE_STATE;}
 O->CpuEligible=Eligible;O->RetirementStatus=Slot->CleanupStatus;O->Mode=RetireAwait;
 KeReleaseSpinLock(&O->RefLock,Q);
 Slot->Runtime=nullptr;*Token=O; // transfer slot reference; thread waits for Forwarded
 return STATUS_SUCCESS;
}
void Runtime::Forwarded(void *Token){
 if(!Token)return;auto O=static_cast<Runtime *>(Token);
 KIRQL Q;KeAcquireSpinLock(&O->RefLock,&Q);
 if(O->Mode==RetireAwait)O->Mode=O->CpuEligible?RetireCpu:Quarantined;
 KeSetEvent(&O->Changed,IO_NO_INCREMENT,FALSE);KeReleaseSpinLock(&O->RefLock,Q);
 O->Release(); // consume token, no FDO/extension access after dispatch
}
NTSTATUS T70AudioCyclicRetire(T70_AUDIO_CYCLIC_DEVICE *S,void **T){return Runtime::Retire(S,T);}
void T70AudioCyclicForwardReturned(void *T){Runtime::Forwarded(T);}
