// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioCyclicStart.h"
#include "AudioDomainOwner.h"
#include "AudioExportOwner.h"
#include "AudioEndpoint.h"
#include "WaveCyclicFactory.h"
#include "AudioHardware.h"
#include "AudioCapture.h"
#include "SpeechPath.h"
#include "FmCapture.h"
#include <string.h>
extern "C" {
#include "AfeBringup.h"
#include "HeadphoneCodec.h"
#include "HeadsetPresence.h"
#include "CaptureKernel.h"
}
static constexpr ULONG Tag=0x53433741;
static volatile LONG StartsSinceLoad; // MtkRenderDiag: Start calls since the image loaded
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
 MTK_AUDIO_DOMAIN_OWNER Domain;
 MTK_AUDIO_EXPORT_OWNER Exports={};
 MTK_WAVECYCLIC_BOARD Board={};
 MTK_WAVECYCLIC_FACTORY Factory={};
 MTK_AUDIO_ENDPOINT Endpoint={};
 PDEVICE_OBJECT Device=nullptr,Pdo=nullptr;
 // Records, markers and MtkRenderDiag (AudioAttempt.h): noted here, written
 // by the notes thread. This reference is released when the worker ends.
 MTK_AUDIO_NOTES *Notes=nullptr;
 // Both AW88261 targets and their framework parent: configured (powered down,
 // muted) during Start, powered only between RUN and PAUSE/STOP, and only when
 // the optional aw882xx_acf.bin profile was applied (otherwise silent).
 MTK_AUDIO_AMPLIFIERS *Amplifiers=nullptr;
 // Built-in microphone (AudioCapture): borrows this board's AFE mapping and
 // interrupt; quiesced before the board closes and closed after it.
 MtkAudioCapture *Capture=nullptr;
 MTK_CAPTURE_CODEC *CaptureProbe=nullptr;
 MTK_AUDIO_CODEC_POWER *CodecPower=nullptr;
 // FM receive endpoint (FmCapture): borrows the same board as the
 // microphone, opened after it; suspended, quiesced, closed and sealed next
 // to it.
 MtkFmCapture *Fm=nullptr;
 // I2S3 and the amplifiers are on: set and cleared by the stream path and the
 // power-off, read by the worker's records; interlocked.
 volatile LONG SpeakerOn=0;
 volatile LONG HeadphoneOwned=0,OutputMonitor=0;
 bool Playing=false,HeadphoneAfeOwned=false;
 ULONGLONG OutputPollAt=0;
 MTK_HEADPHONE_CODEC *Headphone=nullptr;
 KMUTEX OutputLock;
 // JackLock serializes worker notifications with subdevice withdrawal.
 // The provider callback signals Changed and never enters this lock.
 KMUTEX JackLock;
 MTK_AUDIO_JACK_MONITOR *JackMonitor=nullptr;
 bool JacksPublished=false;
 bool HeadphoneActive(){return InterlockedCompareExchange(&HeadphoneOwned,0,0)!=0;}
 bool Recorded=false;
 bool Speaker(){return InterlockedCompareExchange(&SpeakerOn,0,0)!=0;}
 void SetSpeaker(bool On){InterlockedExchange(&SpeakerOn,On?1:0);}
 // Attempt marker state (MtkAudioAttempt*): set while Start runs, and while
 // the first playback of this boot has not yet stopped cleanly.
 bool Starting=false,StreamMarked=false,StreamProven=false;
 bool CaptureOnly=false; // AFE0 returned AFRS alone, without AMPS
 ULONG Found=0;                      // MTK_AUDIO_ATTEMPT_FOUND of this start
 NTSTATUS StopNoted=STATUS_SUCCESS;  // last I2S3 stop failure recorded
 void StartMark(ULONG Stage){if(Starting)MtkAudioAttemptStage(Notes,Stage);}
 void StreamMarkEnd(bool Proven){
  if(!StreamMarked)return;
  StreamMarked=false;StreamProven=Proven;MtkAudioAttemptEnd(Notes);
 }
 // Adapter power. PortCls serializes its PASSIVE power callbacks; flags shared
 // with the stream path are interlocked. A D0 after Dx may follow a power loss
 // (Fast Startup and hibernate resume reset the SoC; UEFI AudioPowerDxe runs
 // again): the AFE registers and both amplifiers are back at reset values.
 volatile LONG PowerState=PowerDeviceD0; // read by the stream path and the worker
 bool InD0(){return InterlockedCompareExchange(&PowerState,0,0)==PowerDeviceD0;}
 bool PowerRegistered=false;
 volatile LONG RestorePending=0;  // next PAUSE->RUN re-applies amplifiers/DL1
 volatile LONG PlatformLost=0;    // asleep, restoring, or a failed D0 check
 volatile LONG ResumeNotePending=0;
 ULONG ResumeStage=0,ResumeLocation=0,ResumeValue=0;NTSTATUS ResumeStatus=STATUS_SUCCESS;
 // Leaf lock around every amplifier call once Start has opened them: the
 // stream path and the diagnostic reads of the worker thread share the I2C
 // targets. Nothing else is acquired while it is held.
 KMUTEX AmpLock;
 // Outermost lock of this driver around stream ownership: NewStream (through
 // the provider wrapper below), the worker thread's reclaim of a stream
 // PortCls released, and every teardown path that touches Factory or Exports.
 // Order: StreamLock, then DiagLock, then the IRQ executor's mutex or
 // AmpLock. PortCls calls NewStream, PowerChangeState and the SetState of a
 // KS request with its device mutex held (a closing pin's SetState to STOP runs
 // without it), and PcUnregisterSubdevice takes that mutex, so no lock
 // those calls wait for may be held while a filter is withdrawn: ReleaseLocked
 // refuses under StreamLock while a NewStream is admitted, and the capture
 // owners withdraw after dropping their mutex.
 // The exported stream's state mutex (AudioExportOwner) comes before all of
 // these except StreamLock, with which it is never held: every SetState,
 // SetFormat and SetNotificationFreq of PortCls waits for it holding no lock
 // of this driver, the calls below it take OutputLock or DiagLock and then
 // the leaves, never StreamLock, and StreamLock's holders
 // (NewStream, the reclaim, teardown) call the stream itself before it is
 // exported or after PortCls released the export.
 // The microphone's own mutex is never held together with any of these: its
 // stream, D3 and teardown paths take it, then the IRQ executor's mutex or
 // the PMIC lease (never both at once), and are called here only outside
 // StreamLock and DiagLock. The FM owner's mutex sits at the same level as
 // the microphone's: never held with it or with any lock here, it is
 // followed only by the IRQ executor's mutex, and the FM owner is called
 // here only outside StreamLock and DiagLock. The IRQ
 // executor's mutex is a leaf shared by all three paths and held for single
 // register transactions only.
 KMUTEX StreamLock;
 MTK_WAVECYCLIC_MINIPORT_PROVIDER Inner={}; // the factory's own provider
 ULONG ReclaimTries=0;NTSTATUS ReleaseNoted=STATUS_SUCCESS;
 static void Acquire(KMUTEX *M){(void)KeWaitForSingleObject(M,Executive,KernelMode,FALSE,nullptr);}
 static void Drop(KMUTEX *M){(void)KeReleaseMutex(M,FALSE);}
 void ReleaseAmplifiers(){
  // Closes the WDF children before PortCls can delete the FDO. Powers both
  // amplifiers down first if a stream left them up.
  Acquire(&AmpLock);
  if(Amplifiers){auto A=Amplifiers;Amplifiers=nullptr;MtkAudioAmplifiersClose(A);}
  Drop(&AmpLock);
 }
 // Start-time failure record; a later generic board failure does not overwrite it.
 void Record(ULONG Stage,NTSTATUS S,ULONG Location,ULONG Value){
  Recorded=true;if(S!=STATUS_SUCCESS)DiagError(MTK_RENDER_DIAG_WHERE_STAGE|Stage,S,Location,Value);
  MtkAudioRecordStart(Notes,Stage,S,Location,Value);
 }
 // Run-time (stream) failure record.
 void Note(ULONG Stage,NTSTATUS S,ULONG Location,ULONG Value){
  if(S!=STATUS_SUCCESS)DiagError(MTK_RENDER_DIAG_WHERE_STAGE|Stage,S,Location,Value);
  MtkAudioRecordStart(Notes,Stage,S,Location,Value);
 }
 // Render diagnostics (MtkRenderDiag, AudioRenderDiag.h). Observation only:
 // no stream, start or power result depends on anything below, and no
 // register is written. DiagLock guards Diag and the run state and keeps the
 // whole records in sequence as they are noted. Lock order: DiagLock, then
 // the IRQ executor's mutex or AmpLock. Error fields are kept
 // under the DiagSpin spin lock so any PASSIVE path can note an error. The
 // FM section is copied under the FM owner's diagnostic spin lock
 // (MtkFmCaptureDescribe), a leaf: never its mutex.
 KMUTEX DiagLock;KSPIN_LOCK DiagSpin;
 MTK_RENDER_DIAG_RECORD Diag={};
 MTK_WAVECYCLIC_STREAM_INFO DiagStream={};
 ULONG DiagFlags=0,ErrWhere=0,ErrLocation=0,ErrValue=0;NTSTATUS ErrStatus=STATUS_SUCCESS;
 bool DiagClosed=false,DiagRunning=false;
 ULONGLONG DiagRunTime=0;ULONG DiagDue=0;
 volatile LONG DiagKick=0;
 enum {KickRun=1,KickStop=2,KickStream=4,KickRelease=8,KickFm=16};
 // FM section (DiagLock): the owner as opened (it outlives every record:
 // DiagClose precedes its close), the open result, and the timer's state.
 MtkFmCapture *DiagFm=nullptr;bool FmOpened=false;NTSTATUS FmOpenStatus=STATUS_SUCCESS;
 uint32_t FmRunsSeen=0,FmLiveRun=0;ULONG FmDue=0;MTK_RENDER_DIAG_AFE FmLive={};
 static ULONG Ms(ULONGLONG T){return (ULONG)(T/10000);}
 ULONG SinceRun() const{return DiagRunning?Ms(KeQueryInterruptTime()-DiagRunTime):MTK_RENDER_DIAG_NO_TIME;}
 void DiagError(ULONG Where,NTSTATUS S,ULONG Location,ULONG Value){
  KIRQL Q;KeAcquireSpinLock(&DiagSpin,&Q);
  ErrWhere=Where;ErrStatus=S;ErrLocation=Location;ErrValue=Value;KeReleaseSpinLock(&DiagSpin,Q);
 }
 void Wake(){KIRQL Q;KeAcquireSpinLock(&RefLock,&Q);KeSetEvent(&Changed,IO_NO_INCREMENT,FALSE);KeReleaseSpinLock(&RefLock,Q);}
 void DiagKickThread(LONG Bits){
  LONG V=InterlockedCompareExchange(&DiagKick,0,0);
  for(;;){LONG Old=InterlockedCompareExchange(&DiagKick,V|Bits,V);if(Old==V)break;V=Old;}
  Wake();
 }
 // PASSIVE, DiagLock held. D0 does not pin the external domain or bus
 // clocks. Check them before each diagnostic transaction, outside the IRQ
 // executor. A failed observation never changes stream or power state.
 NTSTATUS DiagAfeAccess(){
  if(!Board.Started||!Board.Powered||!Board.Lease||!Board.Irq.Initialized||!InD0()||
     InterlockedCompareExchange(&PlatformLost,0,0))return STATUS_DEVICE_NOT_READY;
  MTK_AUDIO_PLATFORM_RESULT P={};NTSTATUS S=MtkAudioPlatformVerify(&P);
  DiagPlatform(S,P);return S;
 }
 struct DiagAfeWork {MTK_AFE_MAPPED_IO *Map;MTK_RENDER_DIAG_AFE *Out;uint32_t Offset,Cur;int32_t Status;ULONG64 At;};
 static ULONG64 PreciseTime(){ULONG64 Qpc;return KeQueryInterruptTimePrecise(&Qpc);}
 // Worker thread, DiagLock held: one DMA cursor again after a 2 ms wait, with
 // the time that really passed, because the wait ends on a clock tick
 // (KeStallExecutionProcessor is documented for at most 50 us).
 void DiagLater(MTK_RENDER_DIAG_AFE *Out,uint32_t Offset){
  if(Out->Status)return;
  const ULONG64 From=PreciseTime();
  MtkCaptureSleep(nullptr,2000);
  if(DiagAfeAccess()!=STATUS_SUCCESS)return;
  DiagAfeWork W={&Board.Mapping.Mapping,Out,Offset,0,0,0};
  NTSTATUS S=MtkAfeIrqRecoveryExecute(&Board.Irq,[](void *V)->NTSTATUS{
   auto X=static_cast<DiagAfeWork *>(V);
   X->Status=MtkAfeMappedRead32(X->Map,X->Offset,&X->Cur);X->At=PreciseTime();return STATUS_SUCCESS;
  },&W);
  if(S==STATUS_SUCCESS&&!W.Status){Out->LaterCur=W.Cur;Out->LaterUs=(uint32_t)((W.At-From)/10);}
 }
 // PASSIVE, DiagLock held. Through the IRQ executor: serialized with the ISR,
 // the Dx access seal and IRQ teardown, refused once those closed access.
 // Later: DL1_CUR is read again after the snapshot (worker thread only).
 void DiagAfe(MTK_RENDER_DIAG_AFE *Out,bool Later){
  MtkRenderDiagReadAfe(nullptr,nullptr,Out);
  DiagAfeWork W={&Board.Mapping.Mapping,Out,0,0,0,0};
  NTSTATUS S=DiagAfeAccess();
  if(S==STATUS_SUCCESS)
   S=MtkAfeIrqRecoveryExecute(&Board.Irq,[](void *V)->NTSTATUS{
    auto X=static_cast<DiagAfeWork *>(V);MtkRenderDiagReadAfe(X->Map,MtkAfeMappedRead32,X->Out);return STATUS_SUCCESS;
   },&W);
  if(S!=STATUS_SUCCESS)Out->Status=(uint32_t)S;
  Out->Ms=SinceRun();
  if(Later)DiagLater(Out,MtkRenderDiagAfeOffsets[MTK_RENDER_DIAG_AFE_CUR]);
 }
 // Worker thread, DiagLock held: the FM register list the same way, with
 // VUL2_CUR read again; Ms since the FM RUN.
 void DiagFmAfe(MTK_RENDER_DIAG_AFE *Out,ULONG Ms){
  MtkRenderDiagReadFm(nullptr,nullptr,Out);
  DiagAfeWork W={&Board.Mapping.Mapping,Out,0,0,0,0};
  NTSTATUS S=DiagAfeAccess();
  if(S==STATUS_SUCCESS)
   S=MtkAfeIrqRecoveryExecute(&Board.Irq,[](void *V)->NTSTATUS{
    auto X=static_cast<DiagAfeWork *>(V);MtkRenderDiagReadFm(X->Map,MtkAfeMappedRead32,X->Out);return STATUS_SUCCESS;
   },&W);
  if(S!=STATUS_SUCCESS)Out->Status=(uint32_t)S;
  Out->Ms=Ms;
  DiagLater(Out,MtkRenderDiagFmOffsets[MTK_RENDER_DIAG_FM_CUR]);
 }
 // DiagLock held: the FM capture's own timer, on the render schedule from
 // its RUN. True when a timer record is due (registers read into FmLive).
 bool DiagFmTimer(){
  if(DiagClosed||!DiagFm)return false;
  MTK_RENDER_DIAG_FM F;MtkFmCaptureDescribe(DiagFm,&F,nullptr,nullptr);
  if(!(F.Flags&MTK_RENDER_DIAG_FM_RUNNING))return false;
  if(F.Runs!=FmRunsSeen){FmRunsSeen=F.Runs;FmDue=MtkRenderDiagNextDue(0);}
  if(F.MsSinceRun<FmDue)return false;
  DiagFmAfe(&FmLive,F.MsSinceRun);FmLiveRun=F.Runs;FmDue=MtkRenderDiagNextDue(F.MsSinceRun);
  return true;
 }
 // DiagLock held: ms until the FM timer is due, 0 when it is not running.
 ULONG DiagFmWait(){
  if(DiagClosed||!DiagFm)return 0;
  MTK_RENDER_DIAG_FM F;MtkFmCaptureDescribe(DiagFm,&F,nullptr,nullptr);
  if(!(F.Flags&MTK_RENDER_DIAG_FM_RUNNING))return 0;
  if(F.Runs!=FmRunsSeen)return 1;
  return FmDue>F.MsSinceRun?FmDue-F.MsSinceRun:1;
 }
 // PASSIVE, DiagLock held: both amplifiers' register lists under AmpLock.
 void DiagAmps(MTK_RENDER_DIAG_AMP *Out){
  Acquire(&AmpLock);
  for(unsigned C=0;C<2;C++){
   if(Amplifiers)(void)MtkAudioAmplifiersObserve(Amplifiers,C,&Out[C]);
   else{MtkRenderDiagReadAmp(nullptr,nullptr,&Out[C]);Out[C].Status=(uint32_t)STATUS_DEVICE_NOT_READY;}
   Out[C].Ms=SinceRun();
  }
  Drop(&AmpLock);
 }
 static void CopyRing(void *To,const volatile void *From,uint32_t Bytes){(void)RtlCopyDeviceMemory(To,From,Bytes);}
 // PASSIVE, DiagLock held, only while the stream is in RUN (ring alive).
 void DiagScan(){
  if(!DiagRunning||!DiagStream.Ring)return;
  MtkRenderDiagScan(CopyRing,DiagStream.Ring,DiagStream.RingBytes,&Diag.Buffer);Diag.Buffer.Ms=SinceRun();
 }
 void DiagPlatform(NTSTATUS S,const MTK_AUDIO_PLATFORM_RESULT &P){
  Diag.PlatformStatus=(uint32_t)S;Diag.PlatformCode=(uint32_t)P.Code;
  Diag.PlatformLocation=(P.Region<<16)|P.Offset;Diag.PlatformValue=P.Value;
 }
 static uint32_t Peek(volatile LONG &V){return (uint32_t)InterlockedCompareExchange(&V,0,0);}
 // PASSIVE, StreamLock (Factory) and DiagLock held: current counters into
 // Diag.
 void DiagFill(ULONG Reason){
  auto &D=Diag;
  D.Magic=MTK_RENDER_DIAG_MAGIC;D.Version=MTK_RENDER_DIAG_VERSION;D.Size=sizeof D;D.Sequence++;D.Reason=Reason;
  ULONG F=DiagFlags;
  if(DiagRunning)F|=MTK_RENDER_DIAG_RUNNING;
  if(Speaker())F|=MTK_RENDER_DIAG_SPEAKER_ON;
  if(InterlockedCompareExchange(&PlatformLost,0,0))F|=MTK_RENDER_DIAG_PLATFORM_LOST;
  if(InterlockedCompareExchange(&RestorePending,0,0))F|=MTK_RENDER_DIAG_RESTORE_PENDING;
  if(InterlockedCompareExchange(&Board.Irq.Owner.Handler.Faulted,0,0))F|=MTK_RENDER_DIAG_IRQ_FAULTED;
  if(PowerRegistered)F|=MTK_RENDER_DIAG_POWER_REGISTERED;
  D.Flags=F;D.MsSinceRun=SinceRun();D.MsSinceBoot=Ms(KeQueryInterruptTime());
  D.StreamCreates=(uint32_t)Factory.Creates;D.StreamCreateFailures=(uint32_t)Factory.CreateFailures;
  D.LastCreateStatus=(uint32_t)Factory.LastCreateStatus;
  auto &H=Board.Irq.Owner.Handler;
  // Counters the ISR, DPC and stream methods update outside StreamLock.
  D.IsrCalls=Peek(H.Calls);D.IsrDl1=Peek(H.Dl1);D.IsrUnclaimed=Peek(H.Unclaimed);D.IrqLastError=Peek(H.LastError);
  auto &V=Board.Irq.Owner.Service;D.NotifySubmitted=Peek(V.Submitted);D.NotifySuppressed=Peek(V.Suppressed);
  auto &K=Factory.StreamCounters;
  D.PositionCalls=Peek(K.PositionCalls);D.PositionFailures=Peek(K.PositionFailures);D.LastPosition=Peek(K.LastPosition);
  D.SilenceCalls=Peek(K.SilenceCalls);D.SilenceBytes=Peek(K.SilenceBytes);D.NotificationMs=Peek(K.NotificationMs);
  if(Factory.Rate){D.Rate=Factory.Rate;D.Channels=Factory.Channels;}
  D.Bits=Factory.Bits;D.FormatSize=Factory.FormatSize;
  D.AllocatedBytes=DiagStream.AllocatedBytes;D.RingBytes=DiagStream.RingBytes;D.PeriodBytes=DiagStream.PeriodBytes;
  D.PeriodFrames=DiagStream.PeriodFrames;D.DmaBase=DiagStream.DmaBase;D.State=DiagStream.State;
  ULONG Failed=(ULONG)Factory.ReleaseFailures;if(Failed>0xffffffu)Failed=0xffffffu;
  D.StreamReleases=(uint32_t)Factory.Releases;D.ReleaseState=(Factory.ReleaseState&0xffu)|(Failed<<8);
  KIRQL Q;KeAcquireSpinLock(&DiagSpin,&Q);
  D.ErrorWhere=ErrWhere;D.ErrorStatus=(uint32_t)ErrStatus;D.ErrorLocation=ErrLocation;D.ErrorValue=ErrValue;
  KeReleaseSpinLock(&DiagSpin,Q);
  Acquire(&AmpLock);if(Amplifiers)MtkAudioAmplifiersDescribe(Amplifiers,D.Amp,D.AmpFound);Drop(&AmpLock);
  // FM: the owner's section and snapshots (its spin lock only), the fields
  // kept here, and while it runs the timer's read of its registers.
  MTK_RENDER_DIAG_AFE Stopped={};D.Fm=MTK_RENDER_DIAG_FM{};D.FmRun=MTK_RENDER_DIAG_AFE{};
  if(DiagFm)MtkFmCaptureDescribe(DiagFm,&D.Fm,&D.FmRun,&Stopped);else D.Fm.MsSinceRun=MTK_RENDER_DIAG_NO_TIME;
  if(FmOpened){D.Fm.Flags|=MTK_RENDER_DIAG_FM_OPENED;D.Fm.OpenStatus=(uint32_t)FmOpenStatus;}
  if(InterlockedCompareExchange(&H.FmFaulted,0,0))D.Fm.Flags|=MTK_RENDER_DIAG_FM_REFUSED;
  D.Fm.Irq14=Peek(H.Fm);
  if(!(D.Fm.Flags&MTK_RENDER_DIAG_FM_RUNNING))D.FmLatest=Stopped;
  else D.FmLatest=FmLiveRun==D.Fm.Runs?FmLive:MTK_RENDER_DIAG_AFE{};
 }
 // PASSIVE: one whole record, noted for the notes thread; Close also ends
 // all later diagnostics. The factory's stream state is read under
 // StreamLock, which NewStream and the reclaim hold while they change it.
 void DiagWrite(ULONG Reason,bool Close=false){
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  Acquire(&StreamLock);Acquire(&DiagLock);
  if(!DiagClosed){
   DiagFill(Reason);if(Close){DiagClosed=true;DiagRunning=false;}
   MtkAudioRecordRender(Notes,&Diag,sizeof Diag);
  }
  Drop(&DiagLock);Drop(&StreamLock);
 }
 // Teardown entry (PASSIVE): waits for any diagnostic read in progress, then
 // stops them for good. Write leaves a final Close record.
 void DiagClose(bool Write){
  if(Write)DiagWrite(MtkRenderDiagClose,true);
  Acquire(&DiagLock);DiagClosed=true;DiagRunning=false;Drop(&DiagLock);
 }
 // End of a successful Start: start-time flags, then a record.
 void DiagStart(bool Profiled){
  Acquire(&DiagLock);
  Diag.AmpProfileState=Profiled?MTK_AUDIO_AMP_PROFILE_APPLIED:MTK_AUDIO_AMP_PROFILE_ABSENT;
  if(Profiled)DiagFlags|=MTK_RENDER_DIAG_PROFILED;
  Acquire(&AmpLock);if(Amplifiers)MtkAudioAmplifiersDescribe(Amplifiers,Diag.Amp,Diag.AmpFound);Drop(&AmpLock);
  for(auto &A:Diag.AmpFound)if(A.Reset&MTK_RENDER_DIAG_AMP_CONFIG_MASK)DiagFlags|=MTK_RENDER_DIAG_AMP_RETAINED;
  Drop(&DiagLock);
  DiagWrite(MtkRenderDiagStart);
 }
 // In Live mode the PASSIVE worker takes the amplifier snapshot after RUN,
 // the timer snapshots and all writes except Start and Close.
 // Returns ms until the next timer write, 0 for none.
 ULONG DiagService(){
  LONG Kick=InterlockedExchange(&DiagKick,0);
  bool Timer=false;
  Acquire(&DiagLock);
  const bool FmTimer=DiagFmTimer();
  bool Live=!DiagClosed&&DiagRunning;
  if(Live&&(Kick&KickRun)&&Diag.AmpRun[0].Status==(uint32_t)STATUS_PENDING)DiagAmps(Diag.AmpRun);
  if(Live&&SinceRun()>=DiagDue){
   Timer=true;DiagAfe(&Diag.AfeLatest,true);DiagAmps(Diag.AmpLatest);DiagScan();
   DiagDue=MtkRenderDiagNextDue(SinceRun());
  }
  Drop(&DiagLock);
  if(Kick&KickRun)DiagWrite(MtkRenderDiagRun);
  if(Timer)DiagWrite(MtkRenderDiagTimer);
  if(Kick&KickStop)DiagWrite(MtkRenderDiagStop);
  if(Kick&KickStream)DiagWrite(MtkRenderDiagNewStream);
  if(Kick&KickRelease)DiagWrite(MtkRenderDiagRelease);
  if(Kick&KickFm)DiagWrite(MtkRenderDiagFm);
  if(FmTimer)DiagWrite(MtkRenderDiagFmTimer);
  ULONG Wait=0;
  Acquire(&DiagLock);
  if(!DiagClosed&&DiagRunning){ULONG Now=SinceRun();Wait=DiagDue>Now?DiagDue-Now:1;}
  const ULONG FmWait=DiagFmWait();
  if(FmWait&&(!Wait||FmWait<Wait))Wait=FmWait;
  Drop(&DiagLock);
  return Wait;
 }
 // SetState observer (MtkWaveCyclicStream::BindObserver), PASSIVE, around
 // every bound transition. Only the snapshot before leaving RUN reads the
 // amplifiers here (bounded I2C reads, before the stop sequence); the rest
 // is memory and MMIO reads, and the writes are left to the worker thread.
 static void DiagObserve(void *C,KSSTATE From,KSSTATE To,NTSTATUS S){
  auto O=static_cast<Runtime *>(C);
  if(!O||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  LONG Kick=0;
  Acquire(&O->DiagLock);
  if(!O->DiagClosed){
   auto &D=O->Diag;
   if(O->Factory.Stream)O->Factory.Stream->Describe(&O->DiagStream);
   if(S==STATUS_PENDING){
    if((ULONG)To<4)D.SetState[To]++;
    if(From==KSSTATE_RUN&&To!=KSSTATE_RUN&&O->DiagRunning){
     O->DiagAfe(&D.AfeLatest,false);O->DiagAmps(D.AmpLatest);O->DiagScan();O->DiagRunning=false;
    }
   }else{
    D.LastTransition=(ULONG)From|((ULONG)To<<8);D.LastTransitionStatus=(uint32_t)S;
    if(S!=STATUS_SUCCESS){D.SetStateFailures++;O->DiagError(MTK_RENDER_DIAG_WHERE_SET_STATE,S,(ULONG)From,(ULONG)To);}
    else if(To==KSSTATE_RUN&&From!=KSSTATE_RUN){
     D.Runs++;O->DiagRunning=true;O->DiagRunTime=KeQueryInterruptTime();O->DiagDue=MtkRenderDiagNextDue(0);
     O->DiagAfe(&D.AfeRun,false);
     for(auto &A:D.AmpRun){MtkRenderDiagReadAmp(nullptr,nullptr,&A);A.Status=(uint32_t)STATUS_PENDING;}
     Kick|=KickRun;
    }
    if((From==KSSTATE_RUN&&To!=KSSTATE_RUN)||(To==KSSTATE_STOP&&From!=KSSTATE_STOP))Kick|=KickStop;
   }
  }
  Drop(&O->DiagLock);
  if(Kick)O->DiagKickThread(Kick);
 }
 // End of every NewStream (PASSIVE): a failure is noted and written.
 static void DiagCreated(void *C,NTSTATUS S){
  auto O=static_cast<Runtime *>(C);
  if(!O||S==STATUS_SUCCESS)return;
  O->DiagError(MTK_RENDER_DIAG_WHERE_NEW_STREAM,S,O->Factory.FormatSize,0);O->DiagKickThread(KickStream);
 }
 // Factory Reclaim (PASSIVE, StreamLock held), around stopping and freeing a
 // stream PortCls released in state At. Before (PENDING): a last snapshot of
 // a stream left running, while its ring still exists, then no diagnostic
 // path refers to the stream or its ring any more. After: the result is
 // written once (a retried failure with the same status is not rewritten).
 static void DiagReleased(void *C,KSSTATE At,NTSTATUS S){
  auto O=static_cast<Runtime *>(C);
  if(!O||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  bool Kick=false;
  Acquire(&O->DiagLock);
  if(S==STATUS_PENDING){
   if(!O->DiagClosed&&O->DiagRunning){O->DiagAfe(&O->Diag.AfeLatest,false);O->DiagAmps(O->Diag.AmpLatest);O->DiagScan();}
   O->DiagRunning=false;O->DiagStream.Ring=nullptr;O->DiagStream.State=(ULONG)At;
  }else if(!O->DiagClosed){
   if(S!=STATUS_SUCCESS)O->DiagError(MTK_RENDER_DIAG_WHERE_RELEASE,S,(ULONG)At,0);
   Kick=S==STATUS_SUCCESS||S!=O->ReleaseNoted;O->ReleaseNoted=S;
  }
  Drop(&O->DiagLock);
  if(Kick)O->DiagKickThread(KickRelease);
 }
 // Worker thread, Live mode (PASSIVE). The final Release of the exported
 // stream wakes the thread; once PortCls has released it (it closed the
 // pin), the stream is stopped and freed here rather than at the next
 // NewStream. Returns ms until a retry of a failed release, 0 for none.
 ULONG ReclaimService(){
  Acquire(&StreamLock);
  // The worker can wake during BoardOpen or its failure cleanup. Stream
  // starts null and only NewStream can install it under this lock. Check
  // it before reading any flags those startup paths can still be writing.
  // Not in Dx: AFE access is sealed there; the return to D0 wakes the thread.
  const bool Due=Factory.Stream&&Factory.Published&&!Factory.Closing&&Board.Started&&InD0()&&
   InterlockedCompareExchange(&Exports.Gate,0,0)==0;
  NTSTATUS S=Due?MtkWaveCyclicFactoryReclaim(&Factory):STATUS_SUCCESS;
  Drop(&StreamLock);
  if(S==STATUS_SUCCESS||S==STATUS_DEVICE_BUSY){ReclaimTries=0;return 0;}
  // An IRQ notification still returning, or a failed stop.
  return ++ReclaimTries<50?10:1000;
 }
 // Miniport provider: the factory's, with NewStream under StreamLock.
 static NTSTATUS ProviderInit(void *C,PUNKNOWN A,PRESOURCELIST R,IPortWaveCyclic *P){
  auto O=static_cast<Runtime *>(C);return O->Inner.Initialize(O->Inner.Context,A,R,P);
 }
 static NTSTATUS ProviderCreate(void *C,IPortWaveCyclic *P,PKSDATAFORMAT F,
   PMINIPORTWAVECYCLICSTREAM *S,PDMACHANNEL *D,PSERVICEGROUP *G){
  auto O=static_cast<Runtime *>(C);
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  if(O->CaptureOnly)return STATUS_DEVICE_NOT_READY;
  Acquire(&O->StreamLock);NTSTATUS R=O->Inner.Create(O->Inner.Context,P,F,S,D,G);Drop(&O->StreamLock);
  return R;
 }
 static NTSTATUS Create(PDEVICE_OBJECT Device,Runtime **Out){
  void *P=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(Runtime),Tag);if(!P)return STATUS_INSUFFICIENT_RESOURCES;
  auto O=new(P) Runtime;O->Device=Device;
  KeInitializeSpinLock(&O->RefLock);KeInitializeEvent(&O->Changed,NotificationEvent,FALSE);
  KeInitializeMutex(&O->AmpLock,0);KeInitializeMutex(&O->DiagLock,0);
  KeInitializeMutex(&O->StreamLock,0);KeInitializeMutex(&O->OutputLock,0);
  KeInitializeMutex(&O->JackLock,0);
  KeInitializeSpinLock(&O->DiagSpin);
  NTSTATUS Codec=MtkAudioCodecPowerCreate(&O->CodecPower,CodecAdda,O);
  if(Codec!=STATUS_SUCCESS){O->~Runtime();ExFreePoolWithTag(O,Tag);return Codec;}
  OBJECT_ATTRIBUTES A;InitializeObjectAttributes(&A,nullptr,OBJ_KERNEL_HANDLE,nullptr,nullptr);
  HANDLE H=nullptr;NTSTATUS S=IoCreateSystemThread(Device,&H,THREAD_ALL_ACCESS,&A,nullptr,nullptr,Thread,O);
  if(S!=STATUS_SUCCESS){(void)O->ReleaseCodecPower();O->~Runtime();ExFreePoolWithTag(O,Tag);return NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;}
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
 NTSTATUS ReleaseCodecPower(){
  NTSTATUS S=MtkAudioCodecPowerDestroy(CodecPower);
  if(S==STATUS_SUCCESS)CodecPower=nullptr;
  return S;
 }
 void ReleaseSlot(){RequestExit();Release();}
 static NTSTATUS Retire(MTK_AUDIO_CYCLIC_DEVICE *,void **);
 static void Forwarded(void *);
 STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID I,void **Out)override{
  static const GUID Unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
  if(!Out)return STATUS_INVALID_PARAMETER;*Out=nullptr;
  if(!memcmp(&I,&Unknown,sizeof I))*Out=static_cast<IUnknown *>(this);
  else if(!memcmp(&I,&AdapterPowerId,sizeof I))*Out=static_cast<IAdapterPowerManagement *>(this);
  else return STATUS_NOINTERFACE;
  AddRef();return STATUS_SUCCESS;
 }
 static NTSTATUS SealAccess(void *C){
  auto Mapping=static_cast<MTK_AFE_MAPPED_IO *>(C);
  InterlockedExchange(&Mapping->AccessClosed,1);return STATUS_SUCCESS;
 }
 // GSIV 266 is an exclusive level line and a sealed or removed ISR returns
 // FALSE. Under the AFE interrupt lock, while the domain is still verified,
 // turn the owned IRQ0/IRQ13/IRQ14 off (AFE_IRQ_MCU_CON0) and clear every
 // enabled pending MCU status (AFE_IRQ_STATUS_BITS, as stock
 // mt6789_afe_irq_handler), so a stop that failed (or, on surprise removal,
 // was never made) cannot leave the line asserted for an ISR that may no
 // longer touch the AFE.
 static NTSTATUS QuietAccess(void *C){
  auto Mapping=static_cast<MTK_AFE_MAPPED_IO *>(C);
  if(!InterlockedCompareExchange(&Mapping->AccessClosed,0,0)){
   uint32_t On=0,Enabled=0,Status=0;
   if(MtkAfeMappedRead32(Mapping,0x3a0,&On)==0&&(On&0x6001u))
    (void)MtkAfeMappedWrite32(Mapping,0x3a0,On&~0x6001u);
   if(MtkAfeMappedRead32(Mapping,0x3b4,&Enabled)==0&&MtkAfeMappedRead32(Mapping,0x3a4,&Status)==0&&
      (Enabled&Status&0x87ffffffu))
    (void)MtkAfeMappedWrite32(Mapping,0x3a8,Enabled&Status&0x87ffffffu);
  }
  return STATUS_SUCCESS;
 }
 static NTSTATUS SealQuietAccess(void *C){(void)QuietAccess(C);return SealAccess(C);}
 // PortCls has paused the streams before sleep. Close MMIO admission under
 // the interrupt lock so an already running DL1 ISR finishes before the seal.
 // A disconnected or faulted source still needs the ordinary access gate.
 STDMETHODIMP_(void) PowerChangeState(POWER_STATE New)override{
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DEVICE_POWER_STATE Next=New.DeviceState;
  if(Next<PowerDeviceD0||Next>PowerDeviceD3)return;
  const auto Previous=(DEVICE_POWER_STATE)InterlockedExchange(&PowerState,Next);
  if(Next!=PowerDeviceD0&&Previous==PowerDeviceD0){
   // Streams are refused first, so a microphone or FM RUN racing this
   // callback either finished before the suspend (which stops it) or is
   // refused. Then the uplink and the FM path go off while AFE access remains.
   InterlockedExchange(&PlatformLost,1);
   Acquire(&OutputLock);
   Playing=false;
   const NTSTATUS Speech=SpeechStop(true);
   if(Speech)Note(MtkAudioStageSpeaker,Speech,0x53c,MTK_SPEECH_STOP);
   const NTSTATUS Headphone=HeadphoneOff(this,true);
   const NTSTATUS Speaker=SpeakerOff(this,true);
   Drop(&OutputLock);
   MtkAudioTracePower(Previous,Next,MtkAudioPowerTraceHeadphoneOff,
    Headphone!=STATUS_SUCCESS?Headphone:Speaker,0,0);
   if(Capture)MtkAudioCaptureSuspend(Capture);
   if(Fm)MtkFmCaptureSuspend(Fm);
   auto &B=Board;
   const bool IrqSealAttempted=B.Started&&B.Irq.Initialized;
   if(IrqSealAttempted&&B.Powered&&B.Mapping.Mapping.VirtualBase){
    struct OffWork {MTK_AFE_FORMAT_IO Io;MTK_AFE_BRINGUP_RESULT Result;};
    OffWork W={{&B.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},{}};
    (void)MtkAfeIrqRecoveryExecute(&B.Irq,[](void *V)->NTSTATUS{
     auto W=static_cast<OffWork *>(V);W->Result=MtkAfePowerOff(&W->Io,Stall,nullptr);return BringupStatus(W->Result);
    },&W);
   }
   const NTSTATUS IrqSeal=IrqSealAttempted?
    MtkAfeIrqRecoveryExecute(&B.Irq,SealQuietAccess,&B.Mapping.Mapping):STATUS_SUCCESS;
   const bool Fallback=!IrqSealAttempted||IrqSeal!=STATUS_SUCCESS;
   if(Fallback)SealAccess(&B.Mapping.Mapping);
   MtkAudioTracePower(Previous,Next,MtkAudioPowerTraceSeal,IrqSeal,IrqSealAttempted,Fallback);
  }else if(Next==PowerDeviceD0&&Previous!=PowerDeviceD0){Resume(Previous);Wake();} // a pin closed in Dx is released now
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
 void Resume(DEVICE_POWER_STATE Previous){
  auto &B=Board;
  InterlockedExchange(&RestorePending,1);
  if(!B.Started||!B.Powered||!B.Lease||!B.Mapping.Mapping.VirtualBase){
   ULONG Missing=(!B.Started?1u:0u)|(!B.Powered?2u:0u)|(!B.Lease?4u:0u)|
                 (!B.Mapping.Mapping.VirtualBase?8u:0u);
   MtkAudioTracePower(Previous,PowerDeviceD0,MtkAudioPowerTraceResumeSkipped,STATUS_SUCCESS,Missing,0);
   return;
  }
  MTK_AUDIO_PLATFORM_RESULT P={};
  NTSTATUS S=MtkAudioPlatformVerify(&P);
  if(S!=STATUS_SUCCESS){
   // An output clock or pinmux failure still permits AFE teardown once
   // the domain and bus checks have passed. Keep streams refused.
   const bool CoreUnverified=P.Code<MtkAudioPlatformApll2Off||P.Code>=MtkAudioPlatformCodes;
   InterlockedExchange(&B.Mapping.Mapping.AccessClosed,CoreUnverified?1:0);
   const ULONG Location=((ULONG)P.Code<<24)|(P.Region<<16)|P.Offset;
   ResumeFailed(MtkAudioStageResumePlatform,S,Location,P.Value);
   MtkAudioTracePower(Previous,PowerDeviceD0,MtkAudioPowerTraceResumePlatform,S,Location,P.Value);
   return;
  }
  InterlockedExchange(&B.Mapping.Mapping.AccessClosed,0);
  struct Work {MTK_AFE_FORMAT_IO Io;MTK_AFE_BRINGUP_RESULT Result;};
  Work W={{&B.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},{}};
  S=MtkAfeIrqRecoveryExecute(&B.Irq,[](void *V)->NTSTATUS{
   auto W=static_cast<Work *>(V);W->Result=MtkAfePowerOn(&W->Io);return BringupStatus(W->Result);
  },&W);
  if(S!=STATUS_SUCCESS){
   ResumeFailed(MtkAudioStageResumeAfePower,S,W.Result.Offset,W.Result.Value);
   MtkAudioTracePower(Previous,PowerDeviceD0,MtkAudioPowerTraceResumeAfe,S,W.Result.Offset,W.Result.Value);
   return;
  }
  InterlockedExchange(&PlatformLost,0);
  MtkAudioTracePower(Previous,PowerDeviceD0,MtkAudioPowerTraceResumeReady,STATUS_SUCCESS,0,0);
 }
 // Stream path half of the restore (PASSIVE, PAUSE->RUN before the I2S3
 // clocks): amplifier profile/stop state, then the current stream's stopped
 // DL1 registers. Pending is re-armed on failure so the next RUN retries.
 NTSTATUS Restore(){
  InterlockedExchange(&RestorePending,0);
  MTK_AUDIO_AMP_RESULT Amp={};
  Acquire(&AmpLock);NTSTATUS S=MtkAudioAmplifiersRestore(Amplifiers,&Amp);Drop(&AmpLock);
  if(S!=STATUS_SUCCESS){InterlockedExchange(&RestorePending,1);Note(Amp.Stage,S,Amp.Channel,Amp.Detail);return S;}
  if(Factory.Stream){
   S=Factory.Stream->RestoreDl1();
   if(S!=STATUS_SUCCESS){InterlockedExchange(&RestorePending,1);Note(MtkAudioStageSpeaker,S,1,0);return S;}
  }
  return STATUS_SUCCESS;
 }
 static NTSTATUS Claim(void *C){auto O=(Runtime *)C;return MtkAudioDomainAcquire(&O->Domain,O->Device,O->Pdo);}
 static NTSTATUS Unclaim(void *C){return MtkAudioDomainRelease(&((Runtime *)C)->Domain);}
 static NTSTATUS DrainService(void *C){return MtkAudioExportQuiesce(&((Runtime *)C)->Exports);}
 static NTSTATUS Drain(void *C){return MtkAudioExportDrain(&((Runtime *)C)->Exports);}
 static NTSTATUS Recycle(void *C){return MtkAudioExportRecycle(&((Runtime *)C)->Exports);}
 static NTSTATUS Detach(void *C){
  auto O=(Runtime *)C;
  NTSTATUS S=MtkWaveCyclicFactoryClose(&O->Factory);
  return S==STATUS_SUCCESS?Drain(C):S;
 }
 static NTSTATUS Publish(void *C,PMINIPORTWAVECYCLICSTREAM S,PMINIPORTWAVECYCLICSTREAM *Out){
  auto O=(Runtime *)C;return MtkAudioExportWrap(&O->Exports,O,S,Out);
 }
 // Board AccessReady: runs after the software domain claim, before ANY AFE
 // mapping. Validates the two I2C connections (no I/O), proves the stock
 // power/clock/pinmux state read-only, then opens both amplifiers (profile 0
 // applied when aw882xx_acf.bin is staged, otherwise held powered down).
 static NTSTATUS StartAccessReady(void *C){
  auto O=static_cast<Runtime *>(C);
  O->StartMark(MtkAudioStagePlatform);
  auto R=O->Board.Resources;
  // ACPI deliberately omits both amplifier connections if I2T1 is
  // unavailable. Do not accept a partial or malformed pair as that case.
  const ULONG Count=R?R->NumberOfEntriesOfType(CmResourceTypeConnection):0;
  if(!R||(Count!=0&&Count!=2)){
   O->Record(MtkAudioStageResources,STATUS_DEVICE_NOT_READY,0,0);return STATUS_DEVICE_NOT_READY;
  }
  const CM_PARTIAL_RESOURCE_DESCRIPTOR *Connections[2]={};
  for(unsigned Channel=0;Channel<Count;Channel++){
   auto Raw=R->FindUntranslatedEntry(CmResourceTypeConnection,Channel);
   auto Translated=R->FindTranslatedEntry(CmResourceTypeConnection,Channel);
   if(!Raw||!Translated||Raw->Type!=CmResourceTypeConnection||
      Translated->Type!=CmResourceTypeConnection||
      Raw->u.Connection.Class!=CM_RESOURCE_CONNECTION_CLASS_SERIAL||
      Raw->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C||
      Translated->u.Connection.Class!=CM_RESOURCE_CONNECTION_CLASS_SERIAL||
      Translated->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C||
      Raw->u.Connection.IdLowPart!=Translated->u.Connection.IdLowPart||
      Raw->u.Connection.IdHighPart!=Translated->u.Connection.IdHighPart){
    O->Record(MtkAudioStageResources,STATUS_DEVICE_DATA_ERROR,Channel,0);return STATUS_DEVICE_DATA_ERROR;
   }
   // AFE0.AMPS declares 0x34, then 0x35; the target open checks each address.
   Connections[Channel]=Translated;
  }
  MTK_AUDIO_PLATFORM_RESULT Platform={};
  NTSTATUS S=MtkAudioPlatformVerify(&Platform);
  Acquire(&O->DiagLock);O->DiagPlatform(S,Platform);Drop(&O->DiagLock);
  if(S!=STATUS_SUCCESS){
   S=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
   O->Record(MtkAudioStagePlatform,S,((ULONG)Platform.Code<<24)|(Platform.Region<<16)|Platform.Offset,Platform.Value);
   return S;
  }
  if(O->Amplifiers){O->Record(MtkAudioStageAmpOpen,STATUS_INVALID_DEVICE_STATE,2,0);return STATUS_INVALID_DEVICE_STATE;}
  O->CaptureOnly=Count==0;
  if(O->CaptureOnly)return STATUS_SUCCESS;
  O->StartMark(MtkAudioStageAmpOpen);
  MTK_AUDIO_AMP_RESULT Amp={};
  S=MtkAudioAmplifiersOpen(O->Device,O->Pdo,Connections[0],Connections[1],
    MtkAudioBootDiagnostics(O->Notes),&O->Amplifiers,&Amp);
  if(S!=STATUS_SUCCESS){
   O->Amplifiers=nullptr;S=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
   O->Record(Amp.Stage,S,Amp.Channel,Amp.Detail);return S;
  }
  return STATUS_SUCCESS;
 }
 static void Stall(void *,uint32_t Microseconds){KeStallExecutionProcessor(Microseconds);}
 static NTSTATUS BringupStatus(const MTK_AFE_BRINGUP_RESULT &R){
  return R.Completed?STATUS_SUCCESS:(R.Status<0?(NTSTATUS)R.Status:STATUS_DEVICE_NOT_READY);
 }
 // Board PowerOn/PowerOff: AFE-internal clocks and AFE_ON on our own mapping,
 // only reachable after StartAccessReady proved the external prerequisites.
 static NTSTATUS PowerOn(void *C,MTK_AFE_MAPPED_IO *M){
  auto O=static_cast<Runtime *>(C);
  O->StartMark(MtkAudioStageAfePower);
  MTK_AFE_FORMAT_IO Io={M,MtkAfeMappedRead32,MtkAfeMappedWrite32};
  // Diagnostics: the AFE state as found, before this driver writes anything.
  Acquire(&O->DiagLock);
  MtkRenderDiagReadAfe(M,MtkAfeMappedRead32,&O->Diag.AfeFound);O->Diag.AfeFound.Ms=MTK_RENDER_DIAG_NO_TIME;
  Drop(&O->DiagLock);
  // An I2S3 path left on by an earlier session or firmware is switched off
  // first, so every start configures it from the same state.
  auto R=MtkAfeSpeakerReset(&Io);NTSTATUS S=BringupStatus(R);
  Acquire(&O->DiagLock);
  O->Diag.AfeResetWrites=R.Writes;O->Diag.AfeResetStatus=(uint32_t)S;
  if(R.Writes)O->DiagFlags|=MTK_RENDER_DIAG_I2S3_RETAINED;
  Drop(&O->DiagLock);
  if(S==STATUS_SUCCESS){R=MtkAfePowerOn(&Io);S=BringupStatus(R);}
  if(S!=STATUS_SUCCESS)O->Record(MtkAudioStageAfePower,S,R.Offset,R.Value);
  return S;
 }
 static NTSTATUS PowerOff(void *C,MTK_AFE_MAPPED_IO *M){
  auto O=static_cast<Runtime *>(C);
  NTSTATUS S=StopOutput(O,true,true);
  if(S!=STATUS_SUCCESS)return S;
  MTK_AFE_FORMAT_IO Io={M,MtkAfeMappedRead32,MtkAfeMappedWrite32};
  return BringupStatus(MtkAfePowerOff(&Io,Stall,nullptr));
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
 struct SpeakerWork {MTK_AFE_FORMAT_IO Io;ULONG Rate;bool Enable;MTK_AFE_BRINGUP_RESULT Result;};
 static NTSTATUS SpeakerAfe(Runtime *O,bool Enable){
  SpeakerWork W={{&O->Board.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},O->SpeechBusy()?48000u:O->Factory.Rate,Enable,{}};
  // Serialized with the ISR and refused after an IRQ fault or removal.
  return MtkAfeIrqRecoveryExecute(&O->Board.Irq,[](void *V)->NTSTATUS{
   auto W=static_cast<SpeakerWork *>(V);
   W->Result=W->Enable?MtkAfeSpeakerEnable(&W->Io,W->Rate):MtkAfeSpeakerDisable(&W->Io);
   return BringupStatus(W->Result);
  },&W);
 }
 static NTSTATUS SpeakerOff(Runtime *O,bool IgnoreAmplifier){
  if(!O->Speaker())return STATUS_SUCCESS;
  Acquire(&O->AmpLock);
  NTSTATUS A=O->Amplifiers?MtkAudioAmplifiersPowerDown(O->Amplifiers):STATUS_SUCCESS;
  Drop(&O->AmpLock);
  NTSTATUS S=SpeakerAfe(O,false);
  if(S!=STATUS_SUCCESS){
   // The stop returned, so the playback did not hang: its marker ends
   // unproven (the next playback is marked again). A retried stop with the
   // same status is not rewritten.
   if(S!=O->StopNoted){O->StopNoted=S;O->Note(MtkAudioStageSpeaker,S,MTK_AUDIO_SPEAKER_STOP,0);}
   O->StreamMarkEnd(false);return S;
  }
  if(A!=STATUS_SUCCESS&&O->SpeechBusy())return A;
  O->StopNoted=STATUS_SUCCESS;
  O->SetSpeaker(false);
  // The first playback of this boot reached a clean stop.
  O->StreamMarkEnd(true);
  return IgnoreAmplifier?STATUS_SUCCESS:A;
 }
 // PAUSE->RUN, before the DL1 memif/IRQ0 start: I2S3 clocks first, because
 // the amplifiers lock their PLL to BCLK, then amplifier power-up/unmute.
 static NTSTATUS SpeakerOnRoute(Runtime *O){
  NTSTATUS S=SpeakerAfe(O,true);
  if(S!=STATUS_SUCCESS){
   (void)SpeakerAfe(O,false);
   O->Note(MtkAudioStageSpeaker,S,0,0);O->StreamMarkEnd(false);return S;
  }
  O->SetSpeaker(true);
  MTK_AUDIO_AMP_RESULT Amp={};
  Acquire(&O->AmpLock);S=MtkAudioAmplifiersPowerUp(O->Amplifiers,&Amp);Drop(&O->AmpLock);
  if(S!=STATUS_SUCCESS){
   // PowerUp already left both amplifiers down; stop the clocks again.
   if(SpeakerAfe(O,false)==STATUS_SUCCESS)O->SetSpeaker(false);
   O->Note(Amp.Stage,S,Amp.Channel,Amp.Detail);O->StreamMarkEnd(false);return S;
  }
  return STATUS_SUCCESS;
 }
 static NTSTATUS CodecAdda(void *C,MTK_CODEC_ADDA_ACTION Action,BOOLEAN *On){
  auto O=static_cast<Runtime *>(C);
  struct Work {MTK_AFE_MAPPED_IO *Mapping;MTK_CODEC_ADDA_ACTION Action;BOOLEAN *On;};
  Work W={&O->Board.Mapping.Mapping,Action,On};
  return MtkAfeIrqRecoveryExecute(&O->Board.Irq,[](void *V)->NTSTATUS{
   auto X=static_cast<Work *>(V);
   constexpr uint32_t Adda=0x124;
   uint32_t Seen=0;
   int32_t S=MtkAfeMappedRead32(X->Mapping,Adda,&Seen);
   if(S)return (NTSTATUS)S;
   if(X->Action!=MtkCodecAddaRead){
    const uint32_t Wanted=(Seen&~1u)|(X->Action==MtkCodecAddaOn?1u:0u);
    if(Wanted!=Seen){
     S=MtkAfeMappedWrite32(X->Mapping,Adda,Wanted);
     if(S)return (NTSTATUS)S;
     S=MtkAfeMappedRead32(X->Mapping,Adda,&Seen);
     if(S)return (NTSTATUS)S;
     if((Seen^Wanted)&1u)return STATUS_DEVICE_NOT_READY;
    }
   }
   if(X->On)*X->On=(Seen&1u)!=0;
   return STATUS_SUCCESS;
  },&W);
 }
 struct HeadphoneAfeWork {MTK_AFE_FORMAT_IO Io;ULONG Rate;bool Enable,Shared;};
 static NTSTATUS HeadphoneAfe(Runtime *O,bool Enable){
  HeadphoneAfeWork W={{&O->Board.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},
                      O->SpeechBusy()?48000u:O->Factory.Rate,Enable,(bool)MtkHeadphoneCodecShared(O->Headphone)};
  return MtkAfeIrqRecoveryExecute(&O->Board.Irq,[](void *V)->NTSTATUS{
   auto W=static_cast<HeadphoneAfeWork *>(V);
   // The shared owner supplies ADDA Enable on v12. Only the legacy
   // exclusive headphone path may change the shared gate here.
   if(W->Shared)
    return BringupStatus(W->Enable?MtkAfeHeadphoneEnable(&W->Io,W->Rate):MtkAfeHeadphoneDisable(&W->Io));
   constexpr uint32_t Adda=0x124;
   if(!W->Enable){
    NTSTATUS S=BringupStatus(MtkAfeHeadphoneDisable(&W->Io));
    if(S!=STATUS_SUCCESS)return S;
   }
   uint32_t Value=0;
   NTSTATUS S=(NTSTATUS)W->Io.Read32(W->Io.Context,Adda,&Value);
   if(S!=STATUS_SUCCESS)return S;
   uint32_t Wanted=(Value&~1u)|(W->Enable?1u:0u);
   if(Wanted!=Value){
    S=(NTSTATUS)W->Io.Write32(W->Io.Context,Adda,Wanted);
    if(S!=STATUS_SUCCESS)return S;
    S=(NTSTATUS)W->Io.Read32(W->Io.Context,Adda,&Value);
    if(S!=STATUS_SUCCESS)return S;
   }
   if((Value^Wanted)&1u)return STATUS_DEVICE_NOT_READY;
   return W->Enable?BringupStatus(MtkAfeHeadphoneEnable(&W->Io,W->Rate)):STATUS_SUCCESS;
  },&W);
 }
 struct HeadphoneMuteWork {MTK_AFE_FORMAT_IO Io;int Muted;};
 static NTSTATUS HeadphoneMute(Runtime *O,int Muted){
  HeadphoneMuteWork W={{&O->Board.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},Muted};
  return MtkAfeIrqRecoveryExecute(&O->Board.Irq,[](void *V)->NTSTATUS{
   auto W=static_cast<HeadphoneMuteWork *>(V);
   return BringupStatus(MtkAfeHeadphoneSetMute(&W->Io,W->Muted));
  },&W);
 }
 static NTSTATUS HeadphoneOff(Runtime *O,bool AccessAfe){
  if(!O->HeadphoneActive())return STATUS_SUCCESS;
  NTSTATUS First=STATUS_SUCCESS;
  if(AccessAfe&&O->HeadphoneAfeOwned&&MtkHeadphoneCodecEnabled(O->Headphone))First=HeadphoneMute(O,1);
  NTSTATUS Analog=MtkHeadphoneCodecStop(O->Headphone);
  if(!MtkHeadphoneCodecQuiet(O->Headphone))return Analog;
  if(First==STATUS_SUCCESS)First=Analog;
  if(O->HeadphoneAfeOwned&&AccessAfe){
   NTSTATUS S=HeadphoneAfe(O,false);
   if(S!=STATUS_SUCCESS)return S;
   O->HeadphoneAfeOwned=false;
  }
  NTSTATUS S=MtkHeadphoneCodecClose(O->Headphone);
  if(S!=STATUS_SUCCESS)return S;
  O->Headphone=nullptr;
  if(!O->HeadphoneAfeOwned)InterlockedExchange(&O->HeadphoneOwned,0);
  return First;
 }
 static NTSTATUS HeadphoneOnRoute(Runtime *O,const MTK_AUDIO_JACK_STATE &Found){
  MTK_CAPTURE_PINS_RESULT Pins={};
  NTSTATUS S=MtkPlaybackPinsVerify(&Pins);
  if(S!=STATUS_SUCCESS){
   O->Note(MtkAudioStageSpeaker,S,Pins.Pin,Pins.Value);
   return S;
  }
  InterlockedExchange(&O->HeadphoneOwned,1);
  S=MtkHeadphoneCodecOpen(O->CodecPower,&O->Headphone);
  if(S==STATUS_SUCCESS){
   O->HeadphoneAfeOwned=true; // a failed MMIO update still needs rollback
   S=HeadphoneAfe(O,true);
  }
  MTK_AUDIO_JACK_STATE After={};
  if(S==STATUS_SUCCESS){
   S=MtkAudioHeadsetQuery(O->Amplifiers,&After);
   if(S==STATUS_SUCCESS&&(!(After.Flags&MTK_AUDIO_JACK_OUTPUT)||After.Sequence!=Found.Sequence))
    S=STATUS_DEVICE_NOT_READY;
  }
  if(S==STATUS_SUCCESS)S=MtkHeadphoneCodecStart(O->Headphone);
  if(S==STATUS_SUCCESS){
   S=MtkAudioHeadsetQuery(O->Amplifiers,&After);
   if(S==STATUS_SUCCESS&&!(After.Flags&MTK_AUDIO_JACK_OUTPUT))S=STATUS_DEVICE_NOT_READY;
  }
  if(S==STATUS_SUCCESS)S=HeadphoneMute(O,0);
  if(S!=STATUS_SUCCESS){
   NTSTATUS Cleanup=HeadphoneOff(O,true);
   if(Cleanup!=STATUS_SUCCESS)O->Note(MtkAudioStageSpeaker,Cleanup,MTK_AUDIO_SPEAKER_STOP,0x2522);
   return S;
  }
  return STATUS_SUCCESS;
 }
 // Hostless MD1 has no PortCls stream or DMA ring. OutputLock guards all
 // of this state. The PMIC owner excludes a competing microphone RUN even
 // if that pin crossed the interlocked admission check just before START.
 volatile LONG SpeechReserved=0;
 bool SpeechReady=false,SpeechLive=false;
 ULONGLONG SpeechDeadline=0;
 // A hung controller must not hold the analog mic open indefinitely.
 void RenewSpeech(){SpeechDeadline=KeQueryInterruptTime()+35000000ULL;}
 void *SpeechFile=nullptr; // identity only, cleared on file cleanup/close
 MTK_AUDIO_JACK_STATE SpeechJack={};
 MtkSpeechMic SpeechMic;
 MtkSpeechPath SpeechPath;
 bool SpeechBusy(){return InterlockedCompareExchange(&SpeechReserved,0,0)!=0;}
 NTSTATUS SpeechAfe(ULONG Action){
  struct Work {MtkSpeechPath *Path;MTK_AFE_FORMAT_IO Io;ULONG Action;};
  Work W={&SpeechPath,{&Board.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},Action};
  return MtkAfeIrqRecoveryExecute(&Board.Irq,[](void *V)->NTSTATUS{
   auto X=static_cast<Work *>(V);
   switch(X->Action){
   case 0:return X->Path->Probe(X->Io);
   case MTK_SPEECH_START:return X->Path->Connect(X->Io);
   case MTK_SPEECH_CHECK:return X->Path->Verify(X->Io);
   case MTK_SPEECH_MUTE:case MTK_SPEECH_UNMUTE:return X->Path->Mute(X->Io,X->Action==MTK_SPEECH_MUTE);
   case MTK_SPEECH_STOP:return X->Path->Disconnect(X->Io);
   default:return STATUS_INVALID_PARAMETER;
   }
  },&W);
 }
 NTSTATUS SpeechInput(bool Enable,bool AccessAfe){
  const MTK_AUDIO_CAPTURE_PLATFORM P={Device,Notes,{&Board.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},
   &Board.Irq,MtkAfeIrqRecoveryExecute,MtkAfeIrqRecoveryObserve,&Board.Irq.Owner.Handler,
   CaptureAccess,this,CodecPower};
  return SpeechMic.Power(P,Enable,AccessAfe);
 }
 NTSTATUS SpeechStop(bool AccessAfe){
  if(!SpeechBusy())return STATUS_SUCCESS;
  SpeechLive=false;SpeechDeadline=0;
  // Silence MD1 and detach its taps first. Even on IRQ failure power down
  // the analog paths. Keep admission closed if any release is uncertain.
  NTSTATUS First=STATUS_SUCCESS;
  auto NoteFailure=[&](NTSTATUS S){if(!First&&S)First=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;};
  if(SpeechPath.Pending)NoteFailure(AccessAfe?SpeechAfe(MTK_SPEECH_STOP):STATUS_DEVICE_NOT_READY);
  if(SpeechMic.Codec)NoteFailure(SpeechInput(false,AccessAfe));
  NoteFailure(HeadphoneOff(this,AccessAfe));
  if(Speaker()){
   if(AccessAfe)NoteFailure(SpeakerOff(this,false));
   else NoteFailure(STATUS_DEVICE_NOT_READY);
  }
  if(!SpeechPath.Pending&&!SpeechMic.Codec&&!HeadphoneActive()&&!Speaker()){
   SpeechFile=nullptr;InterlockedExchange(&SpeechReserved,0);
  }
  return First;
 }
 NTSTATUS SpeechJackCheck(){
  MTK_AUDIO_JACK_STATE J={};
  NTSTATUS S=MtkAudioHeadsetQuery(Amplifiers,&J);
  if(S)return S;
  return J.Sequence==SpeechJack.Sequence&&J.Flags==SpeechJack.Flags?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
 }
 NTSTATUS SpeechStart(void *File,const MTK_SPEECH_REQUEST &R){
  const bool Probe=R.Action==MTK_SPEECH_PROBE;
  if(Probe){
   if(R.PcmRate||(R.Flags&~MTK_SPEECH_SPEAKER))return STATUS_INVALID_PARAMETER;
  }else if(!(R.Flags&MTK_SPEECH_MD1_PCM2_READY)||R.PcmRate!=48000)return STATUS_NOT_SUPPORTED;
  if(R.Flags&~(MTK_SPEECH_MD1_PCM2_READY|MTK_SPEECH_SPEAKER))return STATUS_INVALID_PARAMETER;
  if(SpeechBusy()||Playing||Speaker()||HeadphoneActive())return STATUS_DEVICE_BUSY;
  if(!SpeechReady||!PowerRegistered||!Amplifiers||CaptureOnly||!Board.Irq.Initialized||
     !InD0()||CaptureAccess(this)!=STATUS_SUCCESS)return STATUS_DEVICE_NOT_READY;
  NTSTATUS S=MtkAudioHeadsetQuery(Amplifiers,&SpeechJack);if(S)return S;
  SpeechPath.Wired=(SpeechJack.Flags&MTK_AUDIO_JACK_OUTPUT)!=0;
  const bool WantWired=(R.Flags&MTK_SPEECH_SPEAKER)==0;
  if(SpeechPath.Wired!=WantWired)return STATUS_DEVICE_NOT_READY;
  if(!SpeechPath.Wired&&(!MtkAudioAmplifiersProfiled(Amplifiers)||(SpeechJack.Flags&MTK_AUDIO_JACK_MIC)))
   return STATUS_DEVICE_NOT_READY;
  if(Probe)return SpeechAfe(0);
  SpeechMic.Input=(SpeechJack.Flags&MTK_AUDIO_JACK_MIC)?MtkCaptureInputHeadset:MtkCaptureInputBuiltIn;
  InterlockedExchange(&SpeechReserved,1);SpeechFile=File;
  S=SpeechAfe(0);
  if(!S)S=SpeechInput(true,true);
  if(!S&&SpeechPath.Wired)S=HeadphoneOnRoute(this,SpeechJack);
  else if(!S){
   // The next ordinary render must still restore its DL1 state after D3.
   MTK_AUDIO_AMP_RESULT Amp={};
   if(InterlockedCompareExchange(&RestorePending,0,0)){
    Acquire(&AmpLock);S=MtkAudioAmplifiersRestore(Amplifiers,&Amp);Drop(&AmpLock);
   }
   if(!S){
    SetSpeaker(true); // even a failed setup can leave the clocks running
    S=SpeakerAfe(this,true);
    if(!S){Acquire(&AmpLock);S=MtkAudioAmplifiersPowerUp(Amplifiers,&Amp);Drop(&AmpLock);}
   }
  }
  if(!S)S=SpeechJackCheck();
  if(!S)S=SpeechAfe(MTK_SPEECH_START);
  if(!S&&(!InD0()||CaptureAccess(this)!=STATUS_SUCCESS))S=STATUS_DEVICE_NOT_READY;
  if(S){NTSTATUS Cleanup=SpeechStop(true);return Cleanup?Cleanup:S;}
  RenewSpeech();SpeechLive=true;Wake();return STATUS_SUCCESS;
 }
 NTSTATUS SpeechRequest(void *File,const MTK_SPEECH_REQUEST *Request){
  // A null request is the file cleanup/close callback. It cannot affect
  // another caller, including one that opened a different KS filter.
  if(!Request){
   if(File!=SpeechFile)return STATUS_SUCCESS;
   SpeechFile=nullptr;
   return InD0()&&!InterlockedCompareExchange(&PlatformLost,0,0)?SpeechStop(true):STATUS_DEVICE_NOT_READY;
  }
  const auto &R=*Request;
  if(R.Version!=MTK_SPEECH_VERSION)return STATUS_INVALID_PARAMETER;
  if(R.Action==MTK_SPEECH_START||R.Action==MTK_SPEECH_PROBE)return SpeechStart(File,R);
  if(R.Flags||R.PcmRate||R.Action<MTK_SPEECH_CHECK||R.Action>MTK_SPEECH_STOP)return STATUS_INVALID_PARAMETER;
  if(SpeechFile&&File!=SpeechFile)return STATUS_DEVICE_BUSY;
  if(!InD0()||CaptureAccess(this)!=STATUS_SUCCESS)return STATUS_DEVICE_NOT_READY;
  if(R.Action==MTK_SPEECH_STOP)return SpeechStop(true);
  if(!SpeechLive||SpeechFile!=File)return STATUS_DEVICE_NOT_READY;
  NTSTATUS S=KeQueryInterruptTime()>=SpeechDeadline?STATUS_DEVICE_NOT_READY:SpeechJackCheck();
  if(!S)S=SpeechAfe(R.Action);
  if(!S&&R.Action==MTK_SPEECH_CHECK)RenewSpeech();
  if(S){NTSTATUS Cleanup=SpeechStop(true);if(Cleanup)return Cleanup;}
  return S;
 }
 NTSTATUS SpeechWithdraw(bool AccessAfe){
  Acquire(&OutputLock);SpeechReady=false;
  NTSTATUS S=SpeechStop(AccessAfe);SpeechFile=nullptr;
  Drop(&OutputLock);return S;
 }
 // OutputLock keeps the passive hotplug poll, the render state callbacks
 // and D0 exit from using the same analog or amplifier path concurrently.
 static NTSTATUS SelectOutput(Runtime *O){
  MTK_AUDIO_JACK_STATE Route={};
  NTSTATUS S=MtkAudioHeadsetQuery(O->Amplifiers,&Route);
  if(S!=STATUS_SUCCESS)return S;
  const bool Wired=(Route.Flags&MTK_AUDIO_JACK_OUTPUT)!=0;
  if(Wired&&MtkHeadphoneCodecEnabled(O->Headphone))return STATUS_SUCCESS;
  if(!Wired&&O->Speaker())return STATUS_SUCCESS;
  S=HeadphoneOff(O,true);
  if(S==STATUS_SUCCESS)S=SpeakerOff(O,false);
  if(S!=STATUS_SUCCESS)return S;
  return Wired?HeadphoneOnRoute(O,Route):SpeakerOnRoute(O);
 }
 static NTSTATUS StreamReady(void *C){
  auto O=static_cast<Runtime *>(C);
  Acquire(&O->OutputLock);
  NTSTATUS S=O->SpeechBusy()?STATUS_DEVICE_BUSY:StreamAccess(C);
  if(S==STATUS_SUCCESS){
   if(!O->StreamProven&&!O->StreamMarked){MtkAudioAttemptStage(O->Notes,MtkAudioStageSpeaker);O->StreamMarked=true;}
   if(InterlockedCompareExchange(&O->RestorePending,0,0))S=O->Restore();
   if(S==STATUS_SUCCESS)S=SelectOutput(O);
   O->Playing=S==STATUS_SUCCESS;
   if(O->Playing)O->OutputPollAt=KeQueryInterruptTime()+2500000ULL;
   if(!O->Playing)O->StreamMarkEnd(false);
  }
  Drop(&O->OutputLock);
  if(S==STATUS_SUCCESS)O->Wake();
  return S;
 }
 static NTSTATUS StopOutput(Runtime *O,bool IgnoreAmplifier,bool AccessAfe){
  Acquire(&O->OutputLock);
  // A closing, never-running render pin does not own the speech sink.
  if(O->SpeechBusy()){Drop(&O->OutputLock);return STATUS_SUCCESS;}
  O->Playing=false;
  NTSTATUS S=HeadphoneOff(O,AccessAfe);
  if(AccessAfe){
   NTSTATUS Speaker=SpeakerOff(O,IgnoreAmplifier);
   if(S==STATUS_SUCCESS)S=Speaker;
  }
  O->StreamMarkEnd(S==STATUS_SUCCESS);
  Drop(&O->OutputLock);
  return S;
 }
 ULONG PollOutput(){
  Acquire(&OutputLock);
  if(SpeechLive&&InterlockedCompareExchange(&OutputMonitor,0,0)&&InD0()&&CaptureAccess(this)==STATUS_SUCCESS){
   // Never move a private conversation to the speaker after jack loss.
   NTSTATUS S=KeQueryInterruptTime()>=SpeechDeadline?STATUS_DEVICE_NOT_READY:SpeechJackCheck();
   if(!S)S=SpeechAfe(MTK_SPEECH_CHECK);
   if(S){(void)SpeechStop(true);Note(MtkAudioStageSpeaker,S,0x53c,MTK_SPEECH_CHECK);}
   Drop(&OutputLock);return S?0:250;
  }
  const bool Running=InterlockedCompareExchange(&OutputMonitor,0,0)&&Playing&&InD0()&&StreamAccess(this)==STATUS_SUCCESS;
  ULONG Wait=0;
  if(Running){
   ULONGLONG Now=KeQueryInterruptTime();
   if(Now>=OutputPollAt||OutputPollAt-Now>10000000ULL){
    NTSTATUS S=SelectOutput(this);
    if(S!=STATUS_SUCCESS&&S!=OutputPollStatus)Note(MtkAudioStageSpeaker,S,0x2522,0);
    OutputPollStatus=S;
    Now=KeQueryInterruptTime();
    OutputPollAt=Now+(S==STATUS_DEVICE_BUSY?10000000ULL:2500000ULL);
   }
   Wait=(ULONG)((OutputPollAt-Now+9999ULL)/10000ULL);
  }
  Drop(&OutputLock);
  return Wait;
 }
 NTSTATUS OutputPollStatus=STATUS_SUCCESS;

 /* The notifier may wake the worker before both filters have registered.
    The start path publishes their lifetime under JackLock once ready. */
 static void JackSignal(void *C){static_cast<Runtime *>(C)->Wake();}
 void OpenJackMonitor(){
  Acquire(&JackLock);
  if(Amplifiers)(void)MtkAudioJackMonitorOpen(Amplifiers,Device,JackSignal,this,&JackMonitor);
  Drop(&JackLock);
 }
 void PublishJacks(){
  Acquire(&JackLock);
  JacksPublished=JackMonitor!=nullptr;
  const bool Ready=JacksPublished;
  Drop(&JackLock);
  if(Ready)Wake();
 }
 void ServiceJacks(){
  Acquire(&JackLock);
  if(JacksPublished){
   MTK_AUDIO_JACK_STATE Jack={};
   MtkAudioJackMonitorRead(JackMonitor,&Jack);
   if(Endpoint.Miniport)Endpoint.Miniport->JackConnected((Jack.Flags&MTK_AUDIO_JACK_OUTPUT)!=0);
   MtkAudioCaptureJackConnected(Capture,(Jack.Flags&MTK_AUDIO_JACK_MIC)!=0);
  }
  Drop(&JackLock);
 }
 NTSTATUS CloseJackMonitor(){
  Acquire(&JackLock);
  JacksPublished=false;
  NTSTATUS S=JackMonitor?MtkAudioJackMonitorClose(JackMonitor):STATUS_SUCCESS;
  if(S==STATUS_SUCCESS)JackMonitor=nullptr;
  Drop(&JackLock);
  return S;
 }

 // With a speaker, microphone and FM refusals never fail Start. Errors are
 // recorded as MtkCapture* and MtkFmCapture*.
 static NTSTATUS CaptureAccess(void *C){
  auto O=static_cast<Runtime *>(C);auto &B=O->Board;
  return B.Started&&B.Powered&&B.Lease&&!InterlockedCompareExchange(&O->PlatformLost,0,0)?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
 }
 static NTSTATUS MicAccess(void *C){
  return static_cast<Runtime *>(C)->SpeechBusy()?STATUS_DEVICE_BUSY:CaptureAccess(C);
 }
 static NTSTATUS CaptureInput(void *C,MTK_CAPTURE_INPUT *Input){
  auto O=static_cast<Runtime *>(C);
  *Input=MtkCaptureInputBuiltIn;
  if(!O->Amplifiers)return STATUS_SUCCESS;
  MTK_AUDIO_JACK_STATE Route={};
  NTSTATUS S=MtkAudioHeadsetQuery(O->Amplifiers,&Route);
  if(S==STATUS_SUCCESS&&(Route.Flags&MTK_AUDIO_JACK_MIC))
   *Input=MtkCaptureInputHeadset;
  // A missing or restarting jack provider leaves the built-in path usable.
  return STATUS_SUCCESS;
 }
 NTSTATUS OpenCapture(PIRP I,PRESOURCELIST R){
  MTK_AUDIO_CAPTURE_PLATFORM C={Device,Notes,{&Board.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},
   &Board.Irq,MtkAfeIrqRecoveryExecute,MtkAfeIrqRecoveryObserve,&Board.Irq.Owner.Handler,
   MicAccess,this,CodecPower,CaptureInput,&CaptureProbe,JackMonitor!=nullptr};
  MtkAudioCapture *M=nullptr;NTSTATUS S=MtkAudioCaptureOpen(&M,I,static_cast<IAdapterPowerManagement *>(this),R,C);
  Capture=M;SpeechReady=S==STATUS_SUCCESS&&M!=nullptr;return S;
 }
 // The FM owner asks for a record (reason 8) after its RUN, stop or failed
 // start, under its own mutex: interlocked bits and the worker's event only.
 static void FmChanged(void *C){static_cast<Runtime *>(C)->DiagKickThread(KickFm);}
 NTSTATUS OpenFm(PIRP I,PRESOURCELIST R){
  MTK_AUDIO_CAPTURE_PLATFORM C={Device,Notes,{&Board.Mapping.Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32},
   &Board.Irq,MtkAfeIrqRecoveryExecute,MtkAfeIrqRecoveryObserve,&Board.Irq.Owner.Handler,CaptureAccess,this};
  MtkFmCapture *M=nullptr;
  NTSTATUS S=MtkFmCaptureOpen(&M,I,static_cast<IAdapterPowerManagement *>(this),R,C,FmChanged);
  Fm=M;
  Acquire(&DiagLock);DiagFm=M;FmOpened=true;FmOpenStatus=S;Drop(&DiagLock);return S;
 }
 static NTSTATUS StreamPrepare(void *C){
  auto O=static_cast<Runtime *>(C);
  return (O->Speaker()||O->HeadphoneActive())?STATUS_DEVICE_NOT_READY:StreamAccess(C);
 }
 // After stock DL1 STOP (RUN->PAUSE): mute/power down, then stop I2S3.
 static NTSTATUS StreamStopped(void *C){return StopOutput(static_cast<Runtime *>(C),false,true);}
 // Stream close after stock STOP: an amplifier I2C error must not keep the
 // stream (and the device) from being released once the clocks are off.
 static NTSTATUS StreamRemove(void *C){return StopOutput(static_cast<Runtime *>(C),true,true);}
};
NTSTATUS MtkAudioCyclicSpeech(MTK_AUDIO_CYCLIC_DEVICE *Slot,void *File,const MTK_SPEECH_REQUEST *Request){
 if(!Slot||!Slot->Runtime||!File||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_DEVICE_NOT_READY;
 auto O=static_cast<Runtime *>(Slot->Runtime);
 Runtime::Acquire(&O->OutputLock);
 NTSTATUS S=O->SpeechRequest(File,Request);
 Runtime::Drop(&O->OutputLock);
 return S&&NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
}
void MtkAudioCyclicStopSpeech(MTK_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||!Slot->Runtime||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
 auto O=static_cast<Runtime *>(Slot->Runtime);
 NTSTATUS S=O->SpeechWithdraw(O->InD0()&&!InterlockedCompareExchange(&O->PlatformLost,0,0));
 if(S)O->Note(MtkAudioStageSpeaker,S,0x53c,MTK_SPEECH_STOP);
}
static NTSTATUS ReleaseLocked(MTK_AUDIO_CYCLIC_DEVICE *,Runtime *);
NTSTATUS MtkAudioCyclicRelease(MTK_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 auto O=(Runtime *)Slot->Runtime;if(!O){Slot->CleanupStatus=STATUS_SUCCESS;return STATUS_SUCCESS;}
 InterlockedExchange(&O->OutputMonitor,0);
 NTSTATUS S=O->SpeechWithdraw(O->InD0()&&!InterlockedCompareExchange(&O->PlatformLost,0,0));
 if(!S)S=O->CloseJackMonitor();
 if(S!=STATUS_SUCCESS){Slot->CleanupStatus=S;return S;}
 // Final diagnostic record; no diagnostic I/O after this point.
 O->DiagClose(true);
 // The microphone is serialized by its own lock (then the IRQ executor and the
 // PMIC lease) and never takes StreamLock or the diagnostic locks; the FM
 // owner likewise (its lock, then the IRQ executor). Both are quiesced
 // (stopped, then withdrawn without their lock) before and closed after the
 // board teardown, all outside StreamLock, so no path waits on another.
 S=O->Capture?MtkAudioCaptureQuiesce(O->Capture):STATUS_SUCCESS;
 if(S==STATUS_SUCCESS&&O->Fm)S=MtkFmCaptureQuiesce(O->Fm);
 if(S!=STATUS_SUCCESS){Slot->CleanupStatus=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;return Slot->CleanupStatus;}
 // No NewStream or stream reclaim runs while the board is taken down.
 Runtime::Acquire(&O->StreamLock);S=ReleaseLocked(Slot,O);Runtime::Drop(&O->StreamLock);
 if(S!=STATUS_SUCCESS)return S; // initial ref and retry handle stay in FDO
 if(O->Capture){
  S=MtkAudioCaptureClose(O->Capture);
  if(S!=STATUS_SUCCESS){Slot->CleanupStatus=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;return Slot->CleanupStatus;}
  O->Capture=nullptr;
 }
 if(O->Fm){
  S=MtkFmCaptureClose(O->Fm);
  if(S!=STATUS_SUCCESS){Slot->CleanupStatus=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;return Slot->CleanupStatus;}
  O->Fm=nullptr;
 }
 S=MtkCaptureCodecReap(&O->CaptureProbe);
 if(S!=STATUS_SUCCESS){Slot->CleanupStatus=S;return S;}
 S=O->ReleaseCodecPower();
 if(S!=STATUS_SUCCESS){Slot->CleanupStatus=S;return S;}
 O->ReleaseAmplifiers();
 Slot->Runtime=nullptr;O->ReleaseSlot();return STATUS_SUCCESS;
}
static NTSTATUS ReleaseLocked(MTK_AUDIO_CYCLIC_DEVICE *Slot,Runtime *O){
 // No PortCls power callback may reach a board that is being closed. Even if
 // PortCls kept a reference, Resume does nothing once Started is cleared.
 if(O->PowerRegistered){(void)PcUnregisterAdapterPowerManagement(O->Device);O->PowerRegistered=false;}
 // NewStream may still be preparing a provider object before it publishes
 // any export proxy. Drain that admission before touching Factory/board state.
 NTSTATUS Admission=O->Board.Port.Miniport?O->Board.Port.Miniport->QuiesceCalls():STATUS_SUCCESS;
 if(Admission!=STATUS_SUCCESS){Slot->CleanupStatus=Admission;return Admission;}
 // Stop new calls into the exported stream before the stock STOP/rundown path.
 // This does not claim that opaque PortCls service callbacks have drained.
 Admission=MtkAudioExportQuiesce(&O->Exports);
 if(Admission!=STATUS_SUCCESS){Slot->CleanupStatus=Admission;return Admission;}
 O->Board.Started=false;
 NTSTATUS S=MtkAudioEndpointWithdraw(&O->Endpoint);
 if(S==STATUS_SUCCESS)S=MtkWaveCyclicBoardClose(&O->Board);
 if(S==STATUS_SUCCESS)S=MtkAudioEndpointClose(&O->Endpoint);
 if(S!=STATUS_SUCCESS&&NT_SUCCESS(S))S=STATUS_DEVICE_NOT_READY;
 Slot->CleanupStatus=S;return S;
}
static bool ActiveRuntime(Runtime *O){
 auto &B=O->Board;
 return O->SpeechBusy()||B.Started||B.Powered||O->Speaker()||O->HeadphoneActive()||B.Mapping.Mapping.VirtualBase||B.Lease||B.Irq.Initialized||
  O->Factory.Stream||O->Factory.Buffer.Channel||O->Factory.Published||
  O->Endpoint.Registered||O->Endpoint.Connected||B.Port.Registered||O->JackMonitor||MtkAudioCaptureActive(O->Capture)||
  MtkFmCaptureActive(O->Fm);
}
NTSTATUS MtkAudioCyclicQueryRelease(MTK_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 auto O=(Runtime *)Slot->Runtime;
 // QUERY may be cancelled by another device. Never irreversibly unregister,
 // stop a live stream or close admission until restart/cancel is implemented.
 if(O&&ActiveRuntime(O))return STATUS_DEVICE_NOT_READY;
 return MtkAudioCyclicRelease(Slot);
}
NTSTATUS MtkAudioCyclicSurpriseRemove(MTK_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 Slot->Removing=true;Slot->SurpriseRemoved=true;auto O=(Runtime *)Slot->Runtime;
 if(!O)return STATUS_SUCCESS;
 O->DiagClose(false);
 InterlockedExchange(&O->OutputMonitor,0);
 NTSTATUS JackStatus=O->CloseJackMonitor();
 InterlockedExchange(&O->PlatformLost,1);
 MtkAudioCodecSealAfe(O->CodecPower);
 (void)O->SpeechWithdraw(false);
 (void)Runtime::StopOutput(O,true,false);
 // No further microphone or FM register access (their own locks only; codec
 // powered down through the lease), before the IRQ is surprise-removed.
 if(O->Capture)MtkAudioCaptureSeal(O->Capture);
 if(O->Fm)MtkFmCaptureSeal(O->Fm);
 Runtime::Acquire(&O->StreamLock);
 O->Board.Started=false;O->Factory.Closing=true;
 // Once removal is published the ISR no longer touches the AFE and returns
 // FALSE until the line is disconnected. DL1, VUL12 and VUL2 were not stopped
 // at the AFE above, so while access is still open turn their interrupts off
 // and clear what is latched under the interrupt lock first. The executor
 // refuses only when the ISR faulted (it did the same itself) or the line is
 // closing or not known to be connected.
 if(O->Board.Irq.Initialized)(void)MtkAfeIrqRecoveryExecute(&O->Board.Irq,Runtime::QuietAccess,&O->Board.Mapping.Mapping);
 NTSTATUS Removed=O->Board.Irq.Initialized?MtkAfeIrqRecoverySurpriseRemove(&O->Board.Irq,Runtime::DrainService,O):STATUS_SUCCESS;
 Runtime::Drop(&O->StreamLock);
 if(Removed!=STATUS_SUCCESS){Slot->CleanupStatus=Removed;return Removed;}
 if(JackStatus!=STATUS_SUCCESS){Slot->CleanupStatus=JackStatus;return JackStatus;}
 // Disconnect is not proof of DMA completion. Never use normal MMIO Close or
 // free a buffer still referenced by hardware. Production admission remains
 // sealed until bus quiescence plus final REMOVE/unload ownership is supplied.
 if(ActiveRuntime(O)){Slot->CleanupStatus=STATUS_DEVICE_NOT_READY;return Slot->CleanupStatus;}
 return MtkAudioCyclicRemoveUnpublished(Slot);
}
NTSTATUS MtkAudioCyclicRemove(MTK_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 Slot->Removing=true;
 if(!Slot->SurpriseRemoved){
  NTSTATUS S=MtkAudioCyclicRelease(Slot);
  if(S==STATUS_SUCCESS)return S;
  if(Slot->Runtime&&ActiveRuntime((Runtime *)Slot->Runtime))return S;
 }
 // Retained active state must not be force-freed on failure. The current
 // AccessReady gate stays sealed until asynchronous final-remove ownership is
 // available for a failed STOP or references that outlive this dispatch.
 return MtkAudioCyclicRemoveUnpublished(Slot);
}
NTSTATUS MtkAudioCyclicRemoveUnpublished(MTK_AUDIO_CYCLIC_DEVICE *Slot){
 if(!Slot||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 Slot->Removing=true;
 auto Existing=(Runtime *)Slot->Runtime;
 if(Existing&&ActiveRuntime(Existing)){Slot->CleanupStatus=STATUS_DEVICE_NOT_READY;return Slot->CleanupStatus;}
 NTSTATUS S=MtkAudioCyclicRelease(Slot);if(S==STATUS_SUCCESS)return S;
 auto O=(Runtime *)Slot->Runtime;if(!O)return S;
 O->DiagClose(false);
 auto &B=O->Board;
 // AccessReady is sealed to reject. Confirm the exact absence of anything that
 // could need device access, notification drainage or asynchronous teardown.
 Runtime::Acquire(&O->StreamLock);
 const bool Busy=O->CaptureProbe||O->Capture||O->Fm||O->Endpoint.Port||O->Endpoint.Miniport||O->Endpoint.Registered||O->Endpoint.Connected||
    O->Endpoint.Unregister||O->Endpoint.Unlink||B.Mapping.Mapping.VirtualBase||B.Lease||B.Irq.Initialized||B.Port.Port||
    B.Port.Miniport||B.Port.Registered||B.Port.Unregister||B.BeforeIrqClose||O->Factory.Stream||O->Factory.Buffer.Channel||
    O->Factory.Published||MtkAudioExportDrain(&O->Exports)!=STATUS_SUCCESS;
 Runtime::Drop(&O->StreamLock);
 if(Busy)return S;
 // No hardware resource exists. A retained failed-start owner can release the
 // actual software claim/references directly; do not fail/veto final REMOVE.
 S=MtkAudioDomainRelease(&O->Domain);if(S!=STATUS_SUCCESS)return S;
 B.DomainHeld=false;
 if(B.Resources){auto R=B.Resources;B.Resources=nullptr;R->Release();}
 if(B.Parent){auto P=B.Parent;B.Parent=nullptr;P->Release();}
 S=O->ReleaseCodecPower();
 if(S!=STATUS_SUCCESS){Slot->CleanupStatus=S;return S;}
 O->ReleaseAmplifiers();
 Slot->Runtime=nullptr;Slot->CleanupStatus=STATUS_SUCCESS;O->ReleaseSlot();return STATUS_SUCCESS;
}
NTSTATUS MtkAudioCyclicStart(MTK_AUDIO_CYCLIC_DEVICE *Slot,PDEVICE_OBJECT D,PIRP I,PRESOURCELIST R){
 if(!Slot||!D||!I||!R||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 // The PDO and its notes first: every refusal below leaves a start record.
 PDEVICE_OBJECT P=nullptr;NTSTATUS S=PcGetPhysicalDeviceObject(D,&P);
 if(S!=STATUS_SUCCESS)return NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
 if(!P)return STATUS_NO_SUCH_DEVICE;
 struct Held {MTK_AUDIO_NOTES *N;~Held(){MtkAudioNotesRelease(N);}} Notes={MtkAudioNotesAcquire(D,P)};
 MTK_AUDIO_NOTES *const N=Notes.N;
 if(Slot->Removing){
  MtkAudioRecordStart(N,MtkAudioStageBoard,STATUS_INVALID_DEVICE_STATE,MTK_AUDIO_BOARD_REMOVING,0);
  return STATUS_INVALID_DEVICE_STATE;
 }
 S=MtkAudioCyclicRelease(Slot);
 if(S!=STATUS_SUCCESS){MtkAudioRecordStart(N,MtkAudioStageBoard,S,MTK_AUDIO_BOARD_RETAINED,0);return S;}
 // A marker left by a start or first playback that never returned (bugcheck,
 // hang, hard reset) is recorded; it never refuses a start (AudioAttempt.h).
 MTK_AUDIO_ATTEMPT Attempt={};MtkAudioAttemptBegin(N,&Attempt);
 if(Attempt.Previous)
  MtkAudioRecordStart(N,MtkAudioStageInterrupted,STATUS_SUCCESS,MTK_AUDIO_ATTEMPT_LOCATION(Attempt),Attempt.Previous);
 Runtime *O=nullptr;S=Runtime::Create(D,&O);
 if(S!=STATUS_SUCCESS){MtkAudioRecordStart(N,MtkAudioStageBoard,S,MTK_AUDIO_BOARD_RUNTIME,0);return S;}
 Slot->Runtime=O; // transfer the initial ref BEFORE any fallible board step
 O->Device=D;O->Pdo=P;O->Notes=MtkAudioNotesAcquire(D,P);
 O->Factory.Board=&O->Board;O->Found=MTK_AUDIO_ATTEMPT_FOUND(Attempt);
 O->Diag.StartMsSinceBoot=Runtime::Ms(KeQueryInterruptTime());
 O->Diag.StartsSinceLoad=(uint32_t)InterlockedIncrement(&StartsSinceLoad);
 O->Factory.Contract={O,Runtime::StreamAccess,Runtime::StreamRemove,
   Runtime::StreamPrepare,Runtime::StreamReady,Runtime::StreamStopped,
   Runtime::Drain,Runtime::Publish};
 O->Factory.Contract.Observe=Runtime::DiagObserve;O->Factory.Contract.Created=Runtime::DiagCreated;
 O->Factory.Contract.RecycleExports=Runtime::Recycle;O->Factory.Contract.Released=Runtime::DiagReleased;
 O->Inner=MtkWaveCyclicFactoryProvider(&O->Factory);
 const MTK_WAVECYCLIC_MINIPORT_PROVIDER Provider={O,Runtime::ProviderInit,Runtime::ProviderCreate};
 MTK_WAVECYCLIC_BOARD_CONTRACT C={O,Runtime::Claim,Runtime::Unclaim,
   Runtime::DrainService,Runtime::Detach,Runtime::StartAccessReady,
   Runtime::PowerOn,Runtime::PowerOff};
 O->Starting=true;O->StartMark(MtkAudioStageBoard);
 S=MtkWaveCyclicBoardOpen(&O->Board,D,P,I,O,O,R,Provider,C);
 if(S!=STATUS_SUCCESS&&!O->Recorded)O->Record(MtkAudioStageBoard,NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S,0,0);
 if(S==STATUS_SUCCESS){
  O->StartMark(MtkAudioStageEndpoint);
  O->OpenJackMonitor();
  if(O->CaptureOnly){
   // The shared IRQ needs the internal Wave port. Leave its render filter
   // unpublished and require at least one usable capture endpoint.
   const NTSTATUS Mic=O->OpenCapture(I,R);
   const NTSTATUS Fm=O->OpenFm(I,R);
   if(Mic!=STATUS_SUCCESS&&Fm!=STATUS_SUCCESS)S=NT_SUCCESS(Mic)?STATUS_DEVICE_NOT_READY:Mic;
  }else if(O->JackMonitor)S=MtkAudioEndpointOpenWithJack(&O->Endpoint,D,I,O,R,&O->Board.Port);
  else S=MtkAudioEndpointOpen(&O->Endpoint,D,I,O,R,&O->Board.Port);
  if(S==STATUS_SUCCESS){ // slot owns runtime
   ULONG Value=O->Found;
   if(O->CaptureOnly)Value|=MTK_AUDIO_START_CAPTURE_ONLY|MTK_AUDIO_AMP_PROFILE_ABSENT;
   else if(!MtkAudioAmplifiersProfiled(O->Amplifiers))Value|=MTK_AUDIO_AMP_PROFILE_ABSENT;
   // Adapter power callbacks restore the hardware after Fast Startup or
   // hibernate. A refusal is recorded but does not fail a working Start.
   NTSTATUS Power=PcRegisterAdapterPowerManagement(static_cast<IAdapterPowerManagement *>(O),D);
   if(Power==STATUS_SUCCESS)O->PowerRegistered=true;else Value|=MTK_AUDIO_START_NO_POWER_RESTORE;
   O->Record(MtkAudioStageStarted,STATUS_SUCCESS,Power==STATUS_SUCCESS?0:(ULONG)Power,Value);
   O->Starting=false;MtkAudioAttemptEnd(N);
   O->DiagStart(!(Value&MTK_AUDIO_AMP_PROFILE_ABSENT));
   if(!O->CaptureOnly){
    (void)O->OpenCapture(I,R);
    (void)O->OpenFm(I,R);
    InterlockedExchange(&O->OutputMonitor,1);
    O->Wake();
   }
   O->PublishJacks();
   return STATUS_SUCCESS;
  }
  O->Record(MtkAudioStageEndpoint,NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S,0,0);
 }
 // Failed admission. Cleanup failure remains reachable from this FDO slot and
 // can be retried by Start/query-remove/remove.
 O->Starting=false;
 NTSTATUS Cleanup=MtkAudioCyclicRelease(Slot);
 MtkAudioRecordStartCleanup(N,S,Cleanup);
 MtkAudioAttemptEnd(N);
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
   const auto Notes=O->Notes;
   O->~Runtime();ExFreePoolWithTag(O,Tag);MtkAudioNotesRelease(Notes);
   return; // OS releases its device/code pin after return
  }
  KeReleaseSpinLock(&O->RefLock,Q);
  if(State==RetireCpu){
   // An exported stream holds a Parent ref; its final Release wakes us.
   LONG Gate=InterlockedCompareExchange(&O->Exports.Gate,0,0);
   if((Gate&0x3fffffff)==0){
    Acquire(&O->StreamLock);NTSTATUS S=O->CleanupCpu();Drop(&O->StreamLock);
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
  // Live: render diagnostics (requested writes and the timer while a stream
  // runs). Teardown closes them first; every other mode waits as before.
  // A pin PortCls closed: its stream is stopped and freed first.
  ULONG Retry=State==Live?O->ReclaimService():0;
  ULONG Wait=State==Live?O->DiagService():0;
  if(State==Live)O->ServiceJacks();
  ULONG Route=State==Live?O->PollOutput():0;
  if(Route&&(!Wait||Route<Wait))Wait=Route;
  if(Retry&&(!Wait||Retry<Wait))Wait=Retry;
  LARGE_INTEGER Timeout;Timeout.QuadPart=-10000LL*(LONGLONG)Wait;
  // A dedicated OS-pinned thread, not a system worker-pool thread. Quarantine
  // waits without automatic retries or resource release after uncertain STOP.
  (void)KeWaitForSingleObject(&O->Changed,Executive,KernelMode,FALSE,Wait?&Timeout:nullptr);
 }
}
NTSTATUS Runtime::Retire(MTK_AUDIO_CYCLIC_DEVICE *Slot,void **Token){
 if(!Slot||!Token||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
 *Token=nullptr;auto O=static_cast<Runtime *>(Slot->Runtime);if(!O)return STATUS_SUCCESS;
 Slot->Removing=true;
 InterlockedExchange(&O->OutputMonitor,0);
 NTSTATUS JackStatus=O->CloseJackMonitor();
 if(JackStatus!=STATUS_SUCCESS)Slot->CleanupStatus=JackStatus;
 NTSTATUS ProbeStatus=MtkCaptureCodecReap(&O->CaptureProbe);
 if(ProbeStatus!=STATUS_SUCCESS)Slot->CleanupStatus=ProbeStatus;
 InterlockedExchange(&O->PlatformLost,1);
 O->DiagClose(false);
 MtkAudioCodecSealAfe(O->CodecPower);
 (void)O->SpeechWithdraw(false);
 (void)StopOutput(O,true,false);
 Acquire(&O->StreamLock);
 if(O->PowerRegistered){(void)PcUnregisterAdapterPowerManagement(O->Device);O->PowerRegistered=false;}
 // The subscription can still need the framework parent after a refused
 // close. Once it drains, release the amplifier targets on this FDO.
 if(JackStatus==STATUS_SUCCESS)O->ReleaseAmplifiers();
 auto &B=O->Board;
 NTSTATUS Calls=B.Port.Miniport?B.Port.Miniport->QuiesceCalls():STATUS_SUCCESS;
 if(Calls!=STATUS_SUCCESS)Slot->CleanupStatus=Calls;
 bool Eligible=!O->SpeechBusy()&&ProbeStatus==STATUS_SUCCESS&&JackStatus==STATUS_SUCCESS&&Calls==STATUS_SUCCESS&&!Slot->SurpriseRemoved&&!O->Capture&&!O->Fm&&O->Factory.Closing&&!B.BeforeIrqClose&&!B.Started&&
  (!B.Irq.Initialized||B.Irq.Closed)&&!B.Irq.Owner.Interrupt&&!B.Irq.Work&&!B.Irq.Owner.ConnectionUnknown&&
  !O->Endpoint.Connected&&!O->Endpoint.Registered&&!B.Port.Registered&&
  O->Endpoint.Closing&&B.Port.PublicationClosed&&
  MtkAudioExportQuiesce(&O->Exports)==STATUS_SUCCESS;
 // Finish device-resource teardown before the final REMOVE is forwarded. The
 // pre-created thread's OS reference remains; no new device reference is taken.
 if(Eligible){
  NTSTATUS S=STATUS_SUCCESS;
  if(B.Powered){S=PowerOff(O,&B.Mapping.Mapping);if(S==STATUS_SUCCESS)B.Powered=false;}
  if(S==STATUS_SUCCESS&&B.Lease){S=MtkAfeMappingEnd(&B.Mapping);if(S==STATUS_SUCCESS)B.Lease=false;}
  if(S==STATUS_SUCCESS)S=MtkAfeMappingRelease(&B.Mapping);
  if(S==STATUS_SUCCESS&&B.DomainHeld){S=MtkAudioDomainRelease(&O->Domain);if(S==STATUS_SUCCESS)B.DomainHeld=false;}
  if(S==STATUS_SUCCESS)S=O->ReleaseCodecPower();
  if(S!=STATUS_SUCCESS){Eligible=false;Slot->CleanupStatus=NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;}
 }
 KIRQL Q;KeAcquireSpinLock(&O->RefLock,&Q);
 // A valid serialized slot normally has Live mode. On unexpected state do
 // not leave the only handle in an extension about to disappear: transfer it
 // into quarantined retirement, without retrying cleanup or claiming success.
 if(O->Mode!=Live){Eligible=false;Slot->CleanupStatus=STATUS_INVALID_DEVICE_STATE;}
 O->CpuEligible=Eligible;O->RetirementStatus=Slot->CleanupStatus;O->Mode=RetireAwait;
 KeReleaseSpinLock(&O->RefLock,Q);
 Drop(&O->StreamLock);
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
NTSTATUS MtkAudioCyclicRetire(MTK_AUDIO_CYCLIC_DEVICE *S,void **T){return Runtime::Retire(S,T);}
void MtkAudioCyclicForwardReturned(void *T){Runtime::Forwarded(T);}
