// SPDX-License-Identifier: BSD-2-Clause-Patent
using VOID = void;
#include "AudioDriver.cpp"

extern "C" VOID MtkPmicClientAttach(PDRIVER_OBJECT Driver) { (void)Driver; }
extern "C" VOID MtkPmicClientDetach(VOID) {}

#include "WaveCyclicBoard.h"
#include "AudioEndpoint.h"
#include "AudioCapture.h"
#include "FmCapture.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>
#include <unistd.h>
#include <sys/wait.h>
#include "AudioHardware.h"
#include <cstring>
extern "C" {
#include "AfeBringup.h"
#include "HeadphoneCodec.h"
#include "HeadsetPresence.h"
#include "CaptureKernel.h"
}
static thread_local unsigned Irql;
static std::atomic<unsigned> Checks;
static unsigned Fail,Maps,Unmaps,PdoRefs,Puts,DmaGetCalls,BoardCalls;
static std::atomic<unsigned> Allocations{0},Frees{0};
static unsigned Closes,Withdraws;
static MTK_WAVECYCLIC_BOARD *LastBoard;
static NTSTATUS DispatchStatus;
static NTSTATUS CloseStatus;static unsigned Forwarded,Completed;static bool PoisonRemove;
static NTSTATUS PdoStatus;static PDEVICE_OBJECT AssociatedPdo,ExpectedDevice;
#define C(X) do{Checks++;assert(X);}while(0)
// AudioDuplexTest.cpp builds this file with the real microphone and FM
// owners (MTK_AUDIO_DUPLEX_TEST, MTK_AUDIO_FM_REAL): it supplies the capture,
// IRQ executor, AFE write and DL1 restore fakes and main itself, and observes
// every KMUTEX wait and release, every spin lock and every pool allocation
// through these hooks (unset here).
static void (*MutexObserver)(const void *Mutex,bool Held);
static void (*SpinObserver)(const void *Lock,bool Held);
static void (*PoolObserver)(void *P,size_t Bytes,ULONG Tag);
static unsigned FrameworkCreates,FrameworkDeletes,FrameworkLive;
static bool FailFramework;
static unsigned AmplifierOpens,AmplifierCloses,AmplifierReads,BadAmplifier;
static NTSTATUS AmplifierStartStatus=STATUS_DEVICE_NOT_READY;
// Platform/amplifier/AFE services have their own real-code host tests
// (AudioPlatformTest, AudioHardwareTest, AfeBringupTest, AwStartTest).
static NTSTATUS PlatformStatus=STATUS_DEVICE_NOT_READY;static unsigned PlatformCalls;
static bool ResumeVerify;static MTK_AUDIO_PLATFORM_CODE PlatformFailCode=MtkAudioPlatformDomainOff;
extern "C" NTSTATUS MtkAudioPlatformVerify(MTK_AUDIO_PLATFORM_RESULT *R){
 C(R&&(!FrameworkLive||ResumeVerify));PlatformCalls++;std::memset(R,0,sizeof *R);
 R->Code=PlatformStatus?PlatformFailCode:MtkAudioPlatformReady;R->Offset=0x16c;return PlatformStatus;
}
struct _MTK_AUDIO_AMPLIFIERS {unsigned Magic;};static _MTK_AUDIO_AMPLIFIERS AmpObject;
static NTSTATUS AmpUpStatus,AmpDownStatus;static unsigned AmpUps,AmpDowns;
extern "C" NTSTATUS MtkAudioAmplifiersOpen(PDEVICE_OBJECT F,PDEVICE_OBJECT P,const CM_PARTIAL_RESOURCE_DESCRIPTOR *C0,
 const CM_PARTIAL_RESOURCE_DESCRIPTOR *C1,BOOLEAN BootDiagnostics,MTK_AUDIO_AMPLIFIERS **Out,MTK_AUDIO_AMP_RESULT *R){
 C(!BootDiagnostics);
 C(F==ExpectedDevice&&P==AssociatedPdo&&!FrameworkLive&&Out&&R&&C0&&C1&&PlatformCalls);
 C(C0->u.Connection.IdLowPart==2&&C1->u.Connection.IdLowPart==3&&C0->u.Connection.IdHighPart==1&&C1->u.Connection.IdHighPart==1);
 if(FailFramework){R->Status=STATUS_INSUFFICIENT_RESOURCES;R->Stage=MtkAudioStageAmpOpen;return R->Status;}
 AmplifierReads+=BadAmplifier?BadAmplifier:2;   // identity reads stop at the bad channel
 if(BadAmplifier){R->Status=STATUS_NO_SUCH_DEVICE;R->Stage=MtkAudioStageAmpIdentify;R->Channel=BadAmplifier-1;return R->Status;}
 FrameworkCreates++;FrameworkLive++;AmplifierOpens++;*Out=&AmpObject;R->Status=0;return STATUS_SUCCESS;
}
extern "C" void MtkAudioAmplifiersClose(MTK_AUDIO_AMPLIFIERS *A){C(A==&AmpObject&&FrameworkLive==1);FrameworkLive--;FrameworkDeletes++;AmplifierCloses++;}
// Every amplifier call holds the runtime's amplifier lock: never two at once.
static std::atomic<bool> AmpBusy{false};
static void AmpEnter(){C(!AmpBusy.exchange(true));}
static void AmpLeave(){AmpBusy=false;}
extern "C" NTSTATUS MtkAudioAmplifiersPowerUp(MTK_AUDIO_AMPLIFIERS *A,MTK_AUDIO_AMP_RESULT *R){
 AmpEnter();C(A==&AmpObject&&R);AmpUps++;R->Status=AmpUpStatus;R->Stage=MtkAudioStageAmpPower;AmpLeave();return AmpUpStatus;
}
extern "C" NTSTATUS MtkAudioAmplifiersPowerDown(MTK_AUDIO_AMPLIFIERS *A){AmpEnter();C(A==&AmpObject);AmpDowns++;AmpLeave();return AmpDownStatus;}
// Render diagnostics: amplifier description and bounded register reads.
static std::atomic<unsigned> AmpObserves{0};static NTSTATUS AmpObserveStatus;static uint32_t FoundReset;
extern "C" void MtkAudioAmplifiersDescribe(const MTK_AUDIO_AMPLIFIERS *A,MTK_RENDER_DIAG_AMP_INFO *Info,MTK_RENDER_DIAG_AMP *Found){
 AmpEnter();C(A==&AmpObject&&Info&&Found&&Irql==PASSIVE_LEVEL);
 for(unsigned N=0;N<2;N++){
  Info[N]={};Info[N].ChipId=0x2113;Info[N].PowerUps=7;
  Found[N]={};Found[N].Ms=MTK_RENDER_DIAG_NO_TIME;Found[N].Valid=0xffff;Found[N].Reset=FoundReset;Found[N].Value[4]=0x4103;
 }
 AmpLeave();
}
extern "C" NTSTATUS MtkAudioAmplifiersObserve(MTK_AUDIO_AMPLIFIERS *A,unsigned Channel,MTK_RENDER_DIAG_AMP *Out){
 AmpEnter();C(A==&AmpObject&&Channel<2&&Out&&Irql==PASSIVE_LEVEL);AmpObserves++;
 MtkRenderDiagReadAmp(nullptr,nullptr,Out);Out->Status=(uint32_t)AmpObserveStatus;
 if(!AmpObserveStatus){Out->Valid=0xffff;Out->Value[0]=0x2113;Out->Value[1]=0x0311;Out->Value[4]=0x0000;Out->Value[5]=0x0040u|Channel;}
 AmpLeave();return AmpObserveStatus;
}
static bool AmpProfiled=true;
static NTSTATUS AmpRestoreStatus;static unsigned AmpRestores;
extern "C" NTSTATUS MtkAudioAmplifiersRestore(MTK_AUDIO_AMPLIFIERS *A,MTK_AUDIO_AMP_RESULT *R){
 AmpEnter();C(A==&AmpObject&&R&&FrameworkLive==1&&Irql==PASSIVE_LEVEL);AmpRestores++;
 R->Status=AmpRestoreStatus;R->Stage=MtkAudioStageAmpProfile;R->Channel=1;AmpLeave();return AmpRestoreStatus;
}
// PortCls adapter power registration edge.
static PUNKNOWN PowerObject;static unsigned PowerRegisters,PowerUnregisters;static NTSTATUS PowerRegisterStatus;
NTSTATUS PcRegisterAdapterPowerManagement(PUNKNOWN U,void *D){
 C(U&&D==ExpectedDevice);PowerRegisters++;if(PowerRegisterStatus)return PowerRegisterStatus;
 void *Interface=nullptr;static const GUID Id={0x793417d0,0x35fe,0x11d1,{0xad,0x08,0x00,0xa0,0xc9,0x0a,0xb1,0xb0}};
 C(U->QueryInterface(Id,&Interface)==0&&Interface);PowerObject=(PUNKNOWN)Interface;return 0;
}
NTSTATUS PcUnregisterAdapterPowerManagement(PDEVICE_OBJECT D){
 C(D==ExpectedDevice&&PowerObject);PowerUnregisters++;PowerObject->Release();PowerObject=nullptr;return 0;
}
LONG InterlockedExchange(volatile LONG *P,LONG V){return __atomic_exchange_n(P,V,__ATOMIC_SEQ_CST);}
extern "C" BOOLEAN MtkAudioAmplifiersProfiled(const MTK_AUDIO_AMPLIFIERS *A){C(A==&AmpObject&&FrameworkLive==1);return AmpProfiled;}
// Fail observer startup to exercise its independence from the on-board
// endpoints. Inject a live observer when checking PortCls PnP ordering.
struct MTK_HFP_ADAPTER { bool Busy, Stopped, Final; };
static MTK_HFP_ADAPTER Hfp;
static unsigned HfpReleases;
NTSTATUS MtkHfpAudioStart(MTK_HFP_ADAPTER **Slot,PDEVICE_OBJECT D){C(Slot&&D==ExpectedDevice);return STATUS_NOT_SUPPORTED;}
void MtkHfpAudioStop(MTK_HFP_ADAPTER **Slot,BOOLEAN Final){
 C(Slot);if(!*Slot)return;
 C(*Slot==&Hfp&&ExpectedDevice->DeviceExtension);
 Hfp.Stopped=true;Hfp.Final=Final!=FALSE;
}
void MtkHfpAudioRelease(MTK_HFP_ADAPTER *Adapter){
 C(Adapter==&Hfp&&Hfp.Stopped&&Hfp.Final&&!ExpectedDevice->DeviceExtension);++HfpReleases;
}
NTSTATUS MtkHfpAudioQueryStop(MTK_HFP_ADAPTER *Adapter){
 C(!Adapter||Adapter==&Hfp);return Adapter&&Hfp.Busy?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
}
// Notes: the registry side and its thread have their own test
// (AudioAttemptTest.c). Here the handle is the PDO, every note lands at once,
// and the references are counted: the start's and the runtime's, which the
// worker thread gives back when it ends.
static std::atomic<int> NotesHeld{0};static std::atomic<unsigned> NotesTaken{0};
#define NOTES(N) ((PDEVICE_OBJECT)(N)==AssociatedPdo&&NotesHeld.load()>0)
extern "C" void MtkAudioNotesInitialize(void){}
extern "C" MTK_AUDIO_NOTES *MtkAudioNotesAcquire(PDEVICE_OBJECT F,PDEVICE_OBJECT P){
 C(F==ExpectedDevice&&P==AssociatedPdo&&Irql==PASSIVE_LEVEL);++NotesHeld;++NotesTaken;return (MTK_AUDIO_NOTES *)P;
}
extern "C" void MtkAudioNotesRelease(MTK_AUDIO_NOTES *N){C(NOTES(N));--NotesHeld;}
extern "C" BOOLEAN MtkAudioBootDiagnostics(const MTK_AUDIO_NOTES *){return FALSE;}
static unsigned Records;static ULONG LastStage,LastValue;static NTSTATUS LastRecord;
static ULONG LastLocation;static unsigned Interrupts;static NTSTATUS InterruptStatus;static ULONG InterruptLocation,InterruptValue;
extern "C" void MtkAudioRecordStart(MTK_AUDIO_NOTES *N,ULONG Stage,NTSTATUS S,ULONG L,ULONG V){
 C(NOTES(N));Records++;LastStage=Stage;LastRecord=S;LastLocation=L;LastValue=V;
 if(Stage==MtkAudioStageInterrupted){Interrupts++;InterruptStatus=S;InterruptLocation=L;InterruptValue=V;}
}
static unsigned CleanupRecords;static NTSTATUS CleanupOriginal,CleanupResult;
extern "C" void MtkAudioRecordStartCleanup(MTK_AUDIO_NOTES *N,NTSTATUS Original,NTSTATUS Cleanup){
 C(NOTES(N));CleanupRecords++;CleanupOriginal=Original;CleanupResult=Cleanup;
}
static unsigned PowerTraces;static ULONG PowerTraceStage,PowerTraceLocation;static NTSTATUS PowerTraceStatus;
extern "C" void MtkAudioTracePower(ULONG Previous,ULONG Next,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
 (void)Value;C(Irql==PASSIVE_LEVEL&&Previous!=Next);
 ++PowerTraces;PowerTraceStage=Stage;PowerTraceLocation=Location;PowerTraceStatus=Status;
}
// MtkRenderDiag: a REG_BINARY the notes thread writes in the real driver; kept here in order.
static std::mutex RenderLock;static std::vector<MTK_RENDER_DIAG_RECORD> Renders;
extern "C" void MtkAudioRecordRender(MTK_AUDIO_NOTES *N,const void *R,ULONG Bytes){
 C(NOTES(N)&&R&&Bytes==0x588&&Bytes==sizeof(MTK_RENDER_DIAG_RECORD)&&Irql==PASSIVE_LEVEL);
 MTK_RENDER_DIAG_RECORD D;std::memcpy(&D,R,Bytes);std::lock_guard<std::mutex> L(RenderLock);Renders.push_back(D);
}
static size_t RenderCount(){std::lock_guard<std::mutex> L(RenderLock);return Renders.size();}
static MTK_RENDER_DIAG_RECORD RenderLast(){std::lock_guard<std::mutex> L(RenderLock);C(!Renders.empty());return Renders.back();}
// Attempt marker: a durable REG_DWORD in the real driver (AudioAttemptTest.c),
// one variable here. Begin reports the outcome set below for a marker.
static ULONG AttemptMarker;static unsigned AttemptBegins,AttemptEnds,SpeakerMarks;static ULONG FirstMark,LastMark;
static ULONG AttemptResult=MtkAudioAttemptOtherBuild,AttemptRetry;
extern "C" void MtkAudioAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *A){
 C(NOTES(N)&&A);AttemptBegins++;FirstMark=LastMark=0;
 A->Previous=AttemptMarker;A->Result=AttemptMarker?AttemptResult:(ULONG)MtkAudioAttemptClean;
 A->Retry=AttemptMarker?AttemptRetry:0;
}
extern "C" void MtkAudioAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){
 C(NOTES(N));AttemptMarker=0x100u|Stage;if(!FirstMark)FirstMark=Stage|0x100u;LastMark=Stage;
 if(Stage==MtkAudioStageSpeaker)SpeakerMarks++;
}
extern "C" void MtkAudioAttemptEnd(MTK_AUDIO_NOTES *N){C(NOTES(N));AttemptEnds++;AttemptMarker=0;}
static unsigned AfeOns,AfeOffs,SpeakerEnables,SpeakerDisables;static bool AfeOnFail,SpeakerFail;
static MTK_AFE_BRINGUP_RESULT Bringup(bool Ok){MTK_AFE_BRINGUP_RESULT R={};R.Completed=Ok;R.Status=Ok?0:STATUS_DEVICE_DATA_ERROR;return R;}
// AFE registers exist only for the read-only render diagnostics; every AFE
// sequence that writes is a fake below with its own real-code test.
static bool SpeechFixture=false;
static uint32_t AfeRegs[0x800];static std::atomic<unsigned> AfeDiagReads{0};static NTSTATUS AfeReadStatus;
struct _MTK_AUDIO_CODEC_POWER {
 MTK_CODEC_ADDA_IO Adda;
 void *Context;
 bool Sealed=false;
 unsigned Roles=0;
 std::mutex Mutex;
};
extern "C" NTSTATUS MtkAudioCodecPowerCreate(MTK_AUDIO_CODEC_POWER **Out,MTK_CODEC_ADDA_IO Adda,void *Context){
 C(Out&&Adda&&Context&&Irql==PASSIVE_LEVEL);
 auto P=new MTK_AUDIO_CODEC_POWER;
 P->Adda=Adda;P->Context=Context;*Out=P;return STATUS_SUCCESS;
}
extern "C" NTSTATUS MtkAudioCodecPowerDestroy(MTK_AUDIO_CODEC_POWER *P){
 C(Irql==PASSIVE_LEVEL&&(!P||!P->Roles));delete P;return STATUS_SUCCESS;
}
extern "C" void MtkAudioCodecSealAfe(MTK_AUDIO_CODEC_POWER *P){
 if(P){std::lock_guard<std::mutex> L(P->Mutex);P->Sealed=true;}
}
static NTSTATUS MockCodecTake(MTK_AUDIO_CODEC_POWER *P,unsigned Bit){
 std::lock_guard<std::mutex> L(P->Mutex);
 C(!P->Sealed&&!(P->Roles&Bit));
 if(!P->Roles){
  NTSTATUS S=P->Adda(P->Context,MtkCodecAddaOn,nullptr);
  if(S!=STATUS_SUCCESS)return S;
 }
 P->Roles|=Bit;
 return STATUS_SUCCESS;
}
static NTSTATUS MockCodecDrop(MTK_AUDIO_CODEC_POWER *P,unsigned Bit){
 std::lock_guard<std::mutex> L(P->Mutex);C(P->Roles&Bit);
 if(P->Roles==Bit&&!P->Sealed){
  NTSTATUS S=P->Adda(P->Context,MtkCodecAddaOff,nullptr);
  if(S!=STATUS_SUCCESS)return S;
 }
 P->Roles&=~Bit;return STATUS_SUCCESS;
}
struct _MTK_HEADPHONE_CODEC {bool Open,Enabled;MTK_AUDIO_CODEC_POWER *Power;};
static _MTK_HEADPHONE_CODEC HeadphoneObject;
static std::atomic<ULONG> JackFlags{0},JackEpoch{1};
static std::atomic<unsigned> HeadphoneOns{0},HeadphoneOffs{0},HeadphoneStarts{0};
static std::atomic<unsigned> HeadphoneUnmutes{0},HeadphoneCloses{0};
static NTSTATUS HeadphoneStartStatus=STATUS_SUCCESS;
struct _MTK_AUDIO_JACK_MONITOR {void (*Signal)(void *);void *Context;};
static MTK_AUDIO_JACK_MONITOR JackMonitorFixture;
static bool JackMonitorAvailable=false,JackMonitorOpen=false;
static NTSTATUS JackMonitorStopStatus=STATUS_SUCCESS;
static std::atomic<unsigned> JackMonitorCloses{0};
extern "C" NTSTATUS MtkAudioJackMonitorOpen(MTK_AUDIO_AMPLIFIERS *A,PDEVICE_OBJECT D,
 void (*Signal)(void *),void *Context,MTK_AUDIO_JACK_MONITOR **Out){
 C(A==&AmpObject&&D==ExpectedDevice&&Signal&&Context&&Out&&!JackMonitorOpen);
 *Out=nullptr;
 if(!JackMonitorAvailable)return STATUS_NOT_SUPPORTED;
 JackMonitorFixture={Signal,Context};JackMonitorOpen=true;*Out=&JackMonitorFixture;
 return STATUS_SUCCESS;
}
extern "C" void MtkAudioJackMonitorRead(MTK_AUDIO_JACK_MONITOR *M,MTK_AUDIO_JACK_STATE *State){
 C(M==&JackMonitorFixture&&JackMonitorOpen&&State);
 *State={JackEpoch,JackFlags};
}
extern "C" NTSTATUS MtkAudioJackMonitorClose(MTK_AUDIO_JACK_MONITOR *M){
 C(M==&JackMonitorFixture&&JackMonitorOpen);
 if(JackMonitorStopStatus!=STATUS_SUCCESS)return JackMonitorStopStatus;
 JackMonitorOpen=false;JackMonitorFixture={};++JackMonitorCloses;
 return STATUS_SUCCESS;
}
extern "C" NTSTATUS MtkAudioHeadsetQuery(MTK_AUDIO_AMPLIFIERS *A,MTK_AUDIO_JACK_STATE *Route){
 C(A==&AmpObject&&Route&&Irql==PASSIVE_LEVEL);
 Route->Sequence=JackEpoch;Route->Flags=JackFlags;return STATUS_SUCCESS;
}
extern "C" NTSTATUS MtkHeadphoneCodecOpen(MTK_AUDIO_CODEC_POWER *Power,MTK_HEADPHONE_CODEC **Codec){
 C(Codec&&Power&&!Power->Sealed&&!HeadphoneObject.Open);
 HeadphoneObject.Open=true;HeadphoneObject.Power=Power;*Codec=&HeadphoneObject;
 return MockCodecTake(Power,1u<<MtkCodecHeadphone);
}
extern "C" BOOLEAN MtkHeadphoneCodecShared(const MTK_HEADPHONE_CODEC *Codec){
 return Codec&&Codec->Power;
}
extern "C" NTSTATUS MtkHeadphoneCodecStart(MTK_HEADPHONE_CODEC *Codec){
 C(Codec==&HeadphoneObject&&Codec->Open&&!Codec->Enabled&&Irql==PASSIVE_LEVEL);
 C(AfeRegs[0x124/4]&1);HeadphoneStarts++;
 if(HeadphoneStartStatus==STATUS_SUCCESS)Codec->Enabled=true;
 return HeadphoneStartStatus;
}
extern "C" NTSTATUS MtkHeadphoneCodecStop(MTK_HEADPHONE_CODEC *Codec){
 if(Codec){C(Codec==&HeadphoneObject&&Codec->Open);Codec->Enabled=false;}return STATUS_SUCCESS;
}
extern "C" NTSTATUS MtkHeadphoneCodecClose(MTK_HEADPHONE_CODEC *Codec){
 if(Codec){
  C(Codec==&HeadphoneObject&&Codec->Open&&!Codec->Enabled);
  NTSTATUS S=MockCodecDrop(Codec->Power,1u<<MtkCodecHeadphone);
  if(S!=STATUS_SUCCESS)return S;
  Codec->Power=nullptr;Codec->Open=false;HeadphoneCloses++;
 }
 return STATUS_SUCCESS;
}
extern "C" BOOLEAN MtkHeadphoneCodecEnabled(const MTK_HEADPHONE_CODEC *Codec){return Codec&&Codec->Enabled;}
extern "C" BOOLEAN MtkHeadphoneCodecQuiet(const MTK_HEADPHONE_CODEC *Codec){return !Codec||!Codec->Enabled;}
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfeHeadphoneEnable(const MTK_AFE_FORMAT_IO *Io,uint32_t Rate){
 C(Io&&Rate==48000&&HeadphoneObject.Open&&(AfeRegs[0x124/4]&1));HeadphoneOns++;
 if(SpeechFixture){AfeRegs[0x108/4]=0x83000003;AfeRegs[0x2c/4]=32;AfeRegs[0x30/4]=64;}
 return Bringup(true);
}
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfeHeadphoneSetMute(const MTK_AFE_FORMAT_IO *Io,int Muted){
 C(Io&&HeadphoneObject.Enabled&&(Muted==0||Muted==1));
 if(SpeechFixture)AfeRegs[0x108/4]=(AfeRegs[0x108/4]&~0x1800u)|(Muted?0:0x1800);
 if(!Muted)HeadphoneUnmutes++;
 return Bringup(true);
}
extern "C" NTSTATUS MtkPlaybackPinsVerify(MTK_CAPTURE_PINS_RESULT *Result){
 C(Result&&Irql==PASSIVE_LEVEL);memset(Result,0,sizeof(*Result));return STATUS_SUCCESS;
}
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfeHeadphoneDisable(const MTK_AFE_FORMAT_IO *Io){
 C(Io&&!HeadphoneObject.Enabled);HeadphoneOffs++;
 if(SpeechFixture){AfeRegs[0x108/4]=0;AfeRegs[0x2c/4]=0;AfeRegs[0x30/4]=0;}
 return Bringup(true);
}
extern "C" int32_t MtkAfeMappedRead32(void *,uint32_t A,uint32_t *V){
 C(V&&A<sizeof AfeRegs&&!(A&3));AfeDiagReads++;if(AfeReadStatus)return AfeReadStatus;*V=AfeRegs[A/4];return 0;
}
#ifndef MTK_AUDIO_DUPLEX_TEST
extern "C" int32_t MtkAfeMappedWrite32(void *,uint32_t Offset,uint32_t Value){
 C(Offset==0x124&&HeadphoneObject.Open);AfeRegs[Offset/4]=Value;return STATUS_SUCCESS;
}
#endif
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfePowerOn(const MTK_AFE_FORMAT_IO *Io){C(Io&&Io->Read32==MtkAfeMappedRead32&&Io->Write32==MtkAfeMappedWrite32);AfeOns++;return Bringup(!AfeOnFail);}
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfePowerOff(const MTK_AFE_FORMAT_IO *Io,void (*Stall)(void *,uint32_t),void *){C(Io&&Stall);AfeOffs++;return Bringup(true);}
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfeSpeakerEnable(const MTK_AFE_FORMAT_IO *Io,uint32_t Rate){C(Io&&Rate==48000);SpeakerEnables++;
 if(SpeechFixture){
  AfeRegs[0xdd0/4]=2;AfeRegs[0x3f4/4]=0x435;
  AfeRegs[0x40/4]=0x1a0b;AfeRegs[0x20/4]=32;AfeRegs[0x24/4]=64;}
 return Bringup(!SpeakerFail);
}
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfeSpeakerDisable(const MTK_AFE_FORMAT_IO *Io){C(Io);SpeakerDisables++;
 if(SpeechFixture){AfeRegs[0xdd0/4]=0;AfeRegs[0x3f4/4]=0x434;AfeRegs[0x40/4]=0;AfeRegs[0x20/4]=0;AfeRegs[0x24/4]=0;}
 return Bringup(true);
}
// Start-time I2S3 path reset, before the AFE power-on (not on resume).
static unsigned AfeResets,AfeResetWrites;static bool AfeResetFail;
extern "C" MTK_AFE_BRINGUP_RESULT MtkAfeSpeakerReset(const MTK_AFE_FORMAT_IO *Io){
 C(Io&&Io->Read32==MtkAfeMappedRead32&&Io->Write32==MtkAfeMappedWrite32);AfeResets++;
 auto R=Bringup(!AfeResetFail);R.Writes=AfeResetWrites;return R;
}
// Documented for at most 50 us.
void KeStallExecutionProcessor(ULONG Us){C(Us<=50);}
// The running clock, in 100 ns units. A thread wait ends on a clock tick, so
// 2 ms take up to one period (15.625 ms) longer.
static std::atomic<uint64_t> PreciseClock{0};
ULONG64 KeQueryInterruptTimePrecise(PULONG64 Qpc){C(Qpc!=nullptr);*Qpc=0;return PreciseClock.load();}
static NTSTATUS ExecuteStatus;static unsigned Executes;
#ifndef MTK_AUDIO_DUPLEX_TEST
static bool LoseDomainOnSleep;
extern "C" void MtkCaptureSleep(void *,uint32_t Us){
 C(Us==2000&&Irql==PASSIVE_LEVEL);PreciseClock+=156250;
 if(LoseDomainOnSleep)PlatformStatus=STATUS_DEVICE_NOT_READY;
}
NTSTATUS MtkAfeIrqRecoveryExecute(void *R,NTSTATUS (*F)(void *),void *A){
 C(R==&LastBoard->Irq&&F&&A);Executes++;return ExecuteStatus?ExecuteStatus:F(A);
}
NTSTATUS MtkAfeIrqRecoveryObserve(void *,NTSTATUS (*)(void *),void *){assert(false);return STATUS_DEVICE_NOT_READY;}
// Microphone endpoint (real code: AudioCaptureTest). Opened after a completed
// start without ever failing it, suspended when the adapter leaves D0,
// quiesced before and closed after the speaker board.
static int CaptureToken;static NTSTATUS CaptureOpenStatus;static bool CaptureLive;
static std::atomic<bool> CaptureJackPresent{false};
static unsigned CaptureOpens,CaptureSuspends,CaptureQuiesces,CaptureCloses,CaptureSeals,CaptureQuiescedAt;
#define CAPTURE ((MtkAudioCapture *)&CaptureToken)
NTSTATUS MtkAudioCaptureOpen(MtkAudioCapture **O,PIRP I,PUNKNOWN Parent,PRESOURCELIST R,const MTK_AUDIO_CAPTURE_PLATFORM &P){
 C(O&&I&&Parent&&R&&P.Device==ExpectedDevice&&NOTES(P.Notes)&&P.Irq==&LastBoard->Irq&&
   P.Afe.Read32==MtkAfeMappedRead32&&P.Afe.Write32==MtkAfeMappedWrite32&&P.Execute==MtkAfeIrqRecoveryExecute&&
   P.Observe==MtkAfeIrqRecoveryObserve&&P.Interrupt==&LastBoard->Irq.Owner.Handler&&P.Access&&!CaptureLive&&
   P.WithJack==JackMonitorOpen);
 CaptureOpens++;*O=nullptr;if(CaptureOpenStatus)return CaptureOpenStatus;
 CaptureLive=true;*O=CAPTURE;return STATUS_SUCCESS;
}
extern "C" NTSTATUS MtkCaptureCodecClose(MTK_CAPTURE_CODEC *){C(false);return STATUS_INVALID_DEVICE_STATE;}
NTSTATUS MtkSpeechMic::Power(const MTK_AUDIO_CAPTURE_PLATFORM &,bool,bool){C(false);return STATUS_DEVICE_NOT_READY;}
void MtkAudioCaptureSuspend(MtkAudioCapture *M){C(M==CAPTURE&&CaptureLive);CaptureSuspends++;}
NTSTATUS MtkAudioCaptureQuiesce(MtkAudioCapture *M){C(M==CAPTURE&&CaptureLive);CaptureQuiesces++;CaptureQuiescedAt=Closes;return 0;}
NTSTATUS MtkAudioCaptureClose(MtkAudioCapture *M){
 C(M==CAPTURE&&CaptureLive&&Closes>CaptureQuiescedAt);CaptureCloses++;CaptureLive=false;return 0;
}
void MtkAudioCaptureSeal(MtkAudioCapture *M){C(M==CAPTURE&&CaptureLive);CaptureSeals++;}
void MtkAudioCaptureJackConnected(MtkAudioCapture *M,bool Present){
 if(M){C(M==CAPTURE&&CaptureLive&&JackMonitorOpen);CaptureJackPresent=Present;}
}
bool MtkAudioCaptureActive(MtkAudioCapture *M){return M&&CaptureLive;}
#endif
#ifndef MTK_AUDIO_FM_REAL
// FM endpoint (real code: FmCaptureTest). Opened after the microphone without
// ever failing the start, suspended when the adapter leaves D0, quiesced
// before and closed after the speaker board. A build with the real
// microphone but without the real FM owner leaves FM unpublished.
static int FmToken;static bool FmLive;
#ifdef MTK_AUDIO_DUPLEX_TEST
static NTSTATUS FmOpenStatus=STATUS_DEVICE_NOT_READY;
#else
static NTSTATUS FmOpenStatus;
#endif
static unsigned FmOpens,FmOpenedAfter,FmSuspends,FmQuiesces,FmCloses,FmSeals,FmQuiescedAt;
// Its diagnostic description (the record's FM section) and change requests.
static std::mutex FmDescribeLock;static MTK_RENDER_DIAG_FM FmShadow;
static MTK_RENDER_DIAG_AFE FmRunShadow,FmStoppedShadow;static std::atomic<unsigned> FmDescribes{0};
static void (*FmChanged)(void *);static void *FmChangedContext;
#define FM ((MtkFmCapture *)&FmToken)
NTSTATUS MtkFmCaptureOpen(MtkFmCapture **O,PIRP I,PUNKNOWN Parent,PRESOURCELIST R,const MTK_AUDIO_CAPTURE_PLATFORM &P,
 void (*Changed)(void *)){
 C(O&&I&&Parent&&R&&P.Device==ExpectedDevice&&NOTES(P.Notes)&&P.Irq==&LastBoard->Irq&&
   P.Afe.Read32==MtkAfeMappedRead32&&P.Afe.Write32==MtkAfeMappedWrite32&&P.Execute==MtkAfeIrqRecoveryExecute&&
   P.Observe==MtkAfeIrqRecoveryObserve&&P.Interrupt==&LastBoard->Irq.Owner.Handler&&P.Access&&!FmLive&&Changed);
 FmOpens++;*O=nullptr;FmChanged=Changed;FmChangedContext=P.AccessContext;
#ifndef MTK_AUDIO_DUPLEX_TEST
 FmOpenedAfter=CaptureOpens;
#endif
 if(FmOpenStatus)return FmOpenStatus;
 FmLive=true;*O=FM;return STATUS_SUCCESS;
}
void MtkFmCaptureSuspend(MtkFmCapture *M){C(M==FM&&FmLive);FmSuspends++;}
NTSTATUS MtkFmCaptureQuiesce(MtkFmCapture *M){C(M==FM&&FmLive);FmQuiesces++;FmQuiescedAt=Closes;return 0;}
NTSTATUS MtkFmCaptureClose(MtkFmCapture *M){
 C(M==FM&&FmLive&&Closes>FmQuiescedAt);FmCloses++;FmLive=false;return 0;
}
void MtkFmCaptureSeal(MtkFmCapture *M){C(M==FM&&FmLive);FmSeals++;}
bool MtkFmCaptureActive(MtkFmCapture *M){return M&&FmLive;}
// Called under the runtime's diagnostic locks, only while the owner is open.
void MtkFmCaptureDescribe(MtkFmCapture *M,MTK_RENDER_DIAG_FM *Out,MTK_RENDER_DIAG_AFE *Run,MTK_RENDER_DIAG_AFE *Stopped){
 C(M==FM&&FmLive&&Out);std::lock_guard<std::mutex> L(FmDescribeLock);FmDescribes++;
 *Out=FmShadow;if(Run)*Run=FmRunShadow;if(Stopped)*Stopped=FmStoppedShadow;
}
#endif
unsigned char KeGetCurrentIrql(){return (unsigned char)Irql;}
void *ExAllocatePool2(uint64_t,size_t N,ULONG Tag){
 if(Fail==++Allocations)return nullptr;
 void *P=calloc(1,N);if(P&&PoolObserver)PoolObserver(P,N,Tag);return P;
}
void ExFreePoolWithTag(void *P,ULONG){++Frees;if(PoolObserver)PoolObserver(P,0,0);free(P);}
LONG InterlockedIncrement(volatile LONG *P){return __atomic_add_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedDecrement(volatile LONG *P){return __atomic_sub_fetch(P,1,__ATOMIC_SEQ_CST);}
LONG InterlockedCompareExchange(volatile LONG *P,LONG V,LONG E){__atomic_compare_exchange_n(P,&E,V,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return E;}
void ObReferenceObject(void *P){C(P==ExpectedDevice||P==AssociatedPdo);PdoRefs++;}
void ObDereferenceObject(void *){C(PdoRefs>0);PdoRefs--;}
NTSTATUS PcGetPhysicalDeviceObject(PDEVICE_OBJECT D,PDEVICE_OBJECT *Out){C(D==ExpectedDevice);*Out=AssociatedPdo;return PdoStatus;}
struct HostWaitable {bool IsMutex=false;};
struct HostEvent:HostWaitable {std::mutex Lock;std::condition_variable Cv;bool Set=false,Waiting=false;};
// KMUTEX: recursive for its owning thread, as in the kernel.
struct HostMutex:HostWaitable {std::recursive_mutex Lock;};static std::vector<HostMutex*> HostMutexes;
// Every exported stream makes one, on the thread that opens its pin.
static std::mutex HostMutexLock;
void KeInitializeMutex(KMUTEX *M,ULONG){
 auto H=new HostMutex;H->IsMutex=true;M->Host=H;std::lock_guard<std::mutex> L(HostMutexLock);HostMutexes.push_back(H);
}
LONG KeReleaseMutex(KMUTEX *M,BOOLEAN){if(MutexObserver)MutexObserver(M,false);((HostMutex*)M->Host)->Lock.unlock();return 0;}
// Interrupt time in 100 ns units; only the test advances it.
static std::atomic<uint64_t> Clock{50000000ull};
ULONGLONG KeQueryInterruptTime(){return Clock.load();}
static std::atomic<LONGLONG> LastTimeout{0};
static std::vector<HostEvent*> HostEvents;static std::vector<std::mutex*> HostLocks;
struct HostThread {void (*Routine)(void*);void *Context;std::thread *Running=nullptr;};
static std::vector<HostThread*> HostThreads;static bool FailThread;
static std::atomic<unsigned> BlockedWaits{0};
static unsigned ThreadPins,ThreadCreates;static bool EarlyThread;static std::atomic<unsigned> Waiting{0};
void KeInitializeSpinLock(KSPIN_LOCK *L){auto P=new std::mutex;HostLocks.push_back(P);*L=(uintptr_t)P;}
void KeAcquireSpinLock(KSPIN_LOCK *L,KIRQL *Q){*Q=(KIRQL)Irql;((std::mutex*)*L)->lock();Irql=DISPATCH_LEVEL;if(SpinObserver)SpinObserver(L,true);}
void KeReleaseSpinLock(KSPIN_LOCK *L,KIRQL Q){if(SpinObserver)SpinObserver(L,false);((std::mutex*)*L)->unlock();Irql=Q;}
void KeInitializeEvent(KEVENT *E,EVENT_TYPE,BOOLEAN B){auto H=new HostEvent;H->Set=B;E->Host=H;HostEvents.push_back(H);}
void KeClearEvent(KEVENT *E){auto H=(HostEvent*)E->Host;std::lock_guard<std::mutex>L(H->Lock);H->Set=false;}
LONG KeSetEvent(KEVENT *E,LONG,BOOLEAN){auto H=(HostEvent*)E->Host;std::lock_guard<std::mutex>L(H->Lock);H->Set=true;H->Cv.notify_all();return 0;}
NTSTATUS KeWaitForSingleObject(void *E,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,void *T){
 auto W=(HostWaitable*)((KEVENT*)E)->Host;
 if(W->IsMutex){C(Irql==PASSIVE_LEVEL&&!T);((HostMutex*)W)->Lock.lock();if(MutexObserver)MutexObserver(E,true);return 0;}
 auto H=(HostEvent*)W;std::unique_lock<std::mutex>L(H->Lock);
 if(T){
  // A relative timeout: the fake clock does not move, so wake after 1 ms of
  // real time to let the waiter re-read it.
  auto Due=((LARGE_INTEGER*)T)->QuadPart;C(Due<0);LastTimeout=Due;
  return H->Cv.wait_for(L,std::chrono::milliseconds(1),[&]{return H->Set;})?STATUS_SUCCESS:STATUS_TIMEOUT;
 }
 Waiting++;if(!H->Set)BlockedWaits++;H->Waiting=true;H->Cv.wait(L,[&]{return H->Set;});H->Waiting=false;return 0;
}
NTSTATUS IoCreateSystemThread(void *D,PHANDLE H,ULONG Access,POBJECT_ATTRIBUTES A,HANDLE Process,void *Id,void (*F)(void*),void *Context){
 C(D==ExpectedDevice&&Access==THREAD_ALL_ACCESS&&A->Attributes==OBJ_KERNEL_HANDLE&&!Process&&!Id);ThreadCreates++;
 if(FailThread)return STATUS_INSUFFICIENT_RESOURCES;
 auto T=new HostThread{F,Context};HostThreads.push_back(T);ThreadPins++;*H=T;
 if(EarlyThread){auto W=Waiting.load();T->Running=new std::thread([=]{F(Context);});while(Waiting==W)std::this_thread::yield();}
 return 0;
}
NTSTATUS ZwClose(HANDLE H){C(H!=nullptr);return 0;}
static void RunThreads(){auto Threads=HostThreads;HostThreads.clear();for(auto T:Threads){if(T->Running){T->Running->join();delete T->Running;}else T->Routine(T->Context);ThreadPins--;delete T;}}
static unsigned MiniportQuiesces;
NTSTATUS MtkWaveCyclicMiniport::QuiesceCalls(){MiniportQuiesces++;return STATUS_DEVICE_NOT_READY;}
NTSTATUS MtkWaveCyclicMiniport::Close(NTSTATUS (*)(void*),void*){assert(false);return STATUS_DEVICE_NOT_READY;}
ULONG MtkTopologyMiniport::Release(){assert(false);return 0;}
ULONG MtkWaveCyclicMiniport::Release(){assert(false);return 0;}
NTSTATUS MtkTopologyMiniport::Close(){assert(false);return STATUS_DEVICE_NOT_READY;}
extern "C" NTSTATUS MtkAfeMappingEnd(MTK_AFE_MAPPING_OWNER *O){C(O->ActiveUses>0);--O->ActiveUses;return 0;}
extern "C" NTSTATUS MtkAfeMappingRelease(MTK_AFE_MAPPING_OWNER *O){C(!O->ActiveUses&&!O->Mapping.VirtualBase);return 0;}
class Resources:public IResourceList{
public:ULONG Refs=1,Count=1,IrqCount=1,ConnectionCount=2;
 bool RawMissing=false,TranslatedMissing=false;
 CM_PARTIAL_RESOURCE_DESCRIPTOR D={},RawIrq={},Irq={},RawConnections[2]={},Connections[2]={};
 Resources(){D.Type=CmResourceTypeMemory;D.u.Memory.Start.QuadPart=0x11210000;D.u.Memory.Length=8192;
 RawIrq.Type=Irq.Type=CmResourceTypeInterrupt;
 RawIrq.ShareDisposition=Irq.ShareDisposition=CmResourceShareDeviceExclusive;
 RawIrq.u.Interrupt.Vector=266;Irq.u.Interrupt.Vector=0x456;Irq.u.Interrupt.Level=7;
 for(unsigned Channel=0;Channel<2;Channel++){
  auto &Connection=Connections[Channel];
  Connection.Type=CmResourceTypeConnection;
  Connection.u.Connection.Class=CM_RESOURCE_CONNECTION_CLASS_SERIAL;
  Connection.u.Connection.Type=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C;
  Connection.u.Connection.IdLowPart=Channel+2;
  Connection.u.Connection.IdHighPart=1;
  RawConnections[Channel]=Connection;
 }
 }
 ULONG AddRef()override{return ++Refs;}ULONG Release()override{return --Refs;}
 ULONG NumberOfEntriesOfType(CM_RESOURCE_TYPE T)override{
  if(T==CmResourceTypeConnection)return ConnectionCount;
  return T==CmResourceTypeMemory?Count:IrqCount;
 }
 PCM_PARTIAL_RESOURCE_DESCRIPTOR FindTranslatedEntry(CM_RESOURCE_TYPE T,ULONG Index)override{
  if(T==CmResourceTypeConnection)return Index<2?&Connections[Index]:nullptr;
  return T==CmResourceTypeMemory?&D:TranslatedMissing?nullptr:&Irq;
 }
 PCM_PARTIAL_RESOURCE_DESCRIPTOR FindUntranslatedEntry(CM_RESOURCE_TYPE T,ULONG Index)override{
  if(T==CmResourceTypeConnection)return Index<2?&RawConnections[Index]:nullptr;
  return T==CmResourceTypeMemory?&D:RawMissing?nullptr:&RawIrq;
 }
};
// Only the separately tested board/mapping/IRQ edge is substituted. DriverEntry,
// runtime owner, PDO/domain ownership and export gate are actual production code.
#include "WaveCyclicFactory.h"
#include "AudioEndpoint.h"
// The fixture never owns a concrete stream: Factory.Stream is null or, in the
// stream release test, a placeholder only described (FakeInfo), never used.
// The stream-side DL1 restore has its own real-code test in WaveCyclicStreamTest.
#ifndef MTK_AUDIO_DUPLEX_TEST
NTSTATUS MtkWaveCyclicStream::RestoreDl1(){assert(false);return STATUS_DEVICE_NOT_READY;}
#endif
static MTK_WAVECYCLIC_STREAM_INFO FakeInfo;
void MtkWaveCyclicStream::Describe(MTK_WAVECYCLIC_STREAM_INFO *O) const{C(O!=nullptr);*O=FakeInfo;}
volatile void *RtlCopyDeviceMemory(volatile void *D,const volatile void *S,size_t N){std::memcpy((void *)D,(const void *)S,N);return D;}
static bool PublishFixture;
static MTK_WAVECYCLIC_FACTORY *LastFactory;
struct FixtureStream:IMiniportWaveCyclicStream {
 ULONG Refs=1;ULONG AddRef()override{return ++Refs;}ULONG Release()override{return --Refs;}
 NTSTATUS SetFormat(PKSDATAFORMAT)override{return STATUS_NOT_SUPPORTED;}ULONG SetNotificationFreq(ULONG,PULONG)override{return 0;}
 NTSTATUS SetState(KSSTATE)override{return STATUS_NOT_SUPPORTED;}NTSTATUS GetPosition(PULONG)override{return STATUS_NOT_SUPPORTED;}
 NTSTATUS NormalizePhysicalPosition(PLONGLONG)override{return STATUS_NOT_SUPPORTED;}void Silence(void *,ULONG)override{}
};
static FixtureStream FixtureS;
// Stream release fixture: objects the factory would publish, used across the
// test and worker threads.
#define ATOMREFS std::atomic<ULONG> Refs{1};ULONG AddRef()override{return ++Refs;}ULONG Release()override{return --Refs;}
// AudioDuplexTest supplies the stream's state machine behind the export.
static NTSTATUS (*RelSetState)(KSSTATE);
struct RelStream:IMiniportWaveCyclicStream {ATOMREFS
 NTSTATUS SetFormat(PKSDATAFORMAT)override{return STATUS_NOT_SUPPORTED;}ULONG SetNotificationFreq(ULONG,PULONG)override{return 0;}
 NTSTATUS SetState(KSSTATE S)override{return RelSetState?RelSetState(S):STATUS_NOT_SUPPORTED;}
 NTSTATUS GetPosition(PULONG)override{return STATUS_NOT_SUPPORTED;}
 NTSTATUS NormalizePhysicalPosition(PLONGLONG)override{return STATUS_NOT_SUPPORTED;}void Silence(void *,ULONG)override{}
};
struct RelDma:IDmaChannel {ATOMREFS
 NTSTATUS AllocateBuffer(ULONG,PHYSICAL_ADDRESS*)override{return STATUS_NOT_SUPPORTED;}void FreeBuffer()override{assert(false);}
 void *SystemAddress()override{return nullptr;}ULONG AllocatedBufferSize()override{return 0;}void SetBufferSize(ULONG)override{}
 void CopyTo(void*,void*,ULONG)override{assert(false);}
};
struct RelGroup:IServiceGroup {ATOMREFS std::atomic<PSERVICESINK> Member{nullptr};
 NTSTATUS AddMember(PSERVICESINK S)override{C(!Member.load());S->AddRef();Member=S;return STATUS_SUCCESS;}
 void RemoveMember(PSERVICESINK S)override{C(Member.load()==S);Member=nullptr;S->Release();}
 void RequestService()override{auto M=Member.load();if(M)M->RequestService();}
};
struct RelSink:IServiceSink {ATOMREFS std::atomic<unsigned> Calls{0};void RequestService()override{Calls++;}};
static RelStream RelS;static RelDma RelD;static RelGroup RelG;alignas(16) static char RelPlaceholder[16];
static MTK_WAVECYCLIC_MINIPORT_PROVIDER LastProvider;
static std::atomic<bool> HoldCreate{false},InCreate{false};
// The factory's provider Create as seen by the runtime: a published stream
// PortCls no longer holds is reclaimed first, a live one refuses; success
// publishes the fixture stream through the runtime's real export owner and
// returns PortCls's own channel and group.
static NTSTATUS FakeProviderInit(void *X,PUNKNOWN,PRESOURCELIST,IPortWaveCyclic *){C(X==LastFactory);return STATUS_SUCCESS;}
static NTSTATUS FakeProviderCreate(void *X,IPortWaveCyclic *,PKSDATAFORMAT,PMINIPORTWAVECYCLICSTREAM *S,PDMACHANNEL *D,PSERVICEGROUP *G){
 auto F=(MTK_WAVECYCLIC_FACTORY *)X;C(F==LastFactory&&Irql==PASSIVE_LEVEL);
 InCreate=true;while(HoldCreate.load())std::this_thread::yield();
 InterlockedIncrement(&F->Creates);F->FormatSize=104;
 NTSTATUS R=STATUS_SUCCESS;
 if(F->Stream&&(!F->Published||MtkWaveCyclicFactoryReclaim(F)!=STATUS_SUCCESS))R=STATUS_DEVICE_NOT_READY;
 if(R==STATUS_SUCCESS)R=F->Contract.Publish(F->Contract.Context,&RelS,S);
 if(R==STATUS_SUCCESS){RelD.AddRef();*D=&RelD;RelG.AddRef();*G=&RelG;}
 if(R==STATUS_SUCCESS){F->Stream=(MtkWaveCyclicStream *)(void *)RelPlaceholder;F->Published=true;F->Rate=48000;F->Channels=2;}
 else InterlockedIncrement(&F->CreateFailures);
 InterlockedExchange(&F->LastCreateStatus,R);F->Contract.Created(F->Contract.Context,R);
 InCreate=false;return R;
}
// The factory's Reclaim contract (real streams: WaveCyclicStreamTest): end of
// publication, Released before/after, the stream's Close (provider Remove).
static std::atomic<unsigned> Reclaims{0};static std::atomic<NTSTATUS> ReclaimStatus{STATUS_SUCCESS};
static std::atomic<int> ReclaimAt{KSSTATE_STOP};
// HoldReclaim parks a reclaim inside StreamLock (InReclaim tells the test).
static std::atomic<bool> HoldReclaim{false},InReclaim{false};
NTSTATUS MtkWaveCyclicFactoryReclaim(MTK_WAVECYCLIC_FACTORY *F){
 C(F==LastFactory&&Irql==PASSIVE_LEVEL&&F->Published&&F->Stream&&!F->Closing);Reclaims++;
 InReclaim=true;while(HoldReclaim.load())std::this_thread::yield();InReclaim=false;
 auto &K=F->Contract;NTSTATUS S=K.RecycleExports(K.Context);
 if(S!=STATUS_SUCCESS)return S;
 const KSSTATE At=(KSSTATE)ReclaimAt.load();F->ReleaseState=(ULONG)At;
 K.Released(K.Context,At,STATUS_PENDING);
 S=ReclaimStatus;
 if(S==STATUS_SUCCESS)S=K.Remove(K.Context);
 if(S==STATUS_SUCCESS){F->Published=false;F->Stream=nullptr;F->Rate=F->Channels=0;InterlockedIncrement(&F->Releases);}
 else InterlockedIncrement(&F->ReleaseFailures);
 InterlockedExchange(&F->LastReleaseStatus,S);K.Released(K.Context,At,S);return S;
}
static PMINIPORTWAVECYCLICSTREAM PublicS;
static std::atomic<bool> CpuCloseBlocked{false};
static std::atomic<unsigned> CpuCloseCalls{0};
NTSTATUS MtkWaveCyclicFactoryClose(MTK_WAVECYCLIC_FACTORY *F){
 C(F&&!F->Stream&&!F->Buffer.Channel);CpuCloseCalls++;
 return CpuCloseBlocked?STATUS_DEVICE_NOT_READY:STATUS_SUCCESS;
}
MTK_WAVECYCLIC_MINIPORT_PROVIDER MtkWaveCyclicFactoryProvider(MTK_WAVECYCLIC_FACTORY *F){
 C(F&&F->Board&&F->Contract.Publish&&F->Contract.DrainExports&&F->Contract.RecycleExports&&F->Contract.Released);
 LastFactory=F;return {F,FakeProviderInit,FakeProviderCreate};
}
NTSTATUS MtkWaveCyclicBoardClose(MTK_WAVECYCLIC_BOARD *O){
 Closes++;if(CloseStatus)return CloseStatus;
 if(O->DomainHeld){C(O->Contract.ReleaseDomain(O->Contract.Context)==0);O->DomainHeld=false;}
 if(O->Resources){O->Resources->Release();O->Resources=nullptr;}
 if(O->Parent){O->Parent->Release();O->Parent=nullptr;}return 0;
}
// Real runtime power hooks and stream platform contract after a successful
// admission (amplifiers configured). Board state is faked, never real MMIO.
static bool ExerciseRuntime,PowerInOpen,KeepBoard;
static void ExerciseContracts(MTK_WAVECYCLIC_BOARD *O,const MTK_WAVECYCLIC_BOARD_CONTRACT &K){
 C(K.PowerOn&&K.PowerOff&&FrameworkLive==1);
 MTK_AFE_MAPPED_IO M={};
 C(K.PowerOn(K.Context,&M)==0&&AfeOns==1&&AfeResets==1);
 auto F=LastFactory;auto &S=F->Contract;
 C(S.Access&&S.Remove&&S.Prepare&&S.Ready&&S.Stopped);
 F->Rate=48000;F->Channels=2;C(S.Access(S.Context)==STATUS_DEVICE_NOT_READY); // AFE not yet powered/leased
 O->Powered=true;O->Lease=true;
 for(ULONG Rate: {8000u,44100u,96000u,192000u}){F->Rate=Rate;C(S.Access(S.Context)==STATUS_NOT_SUPPORTED&&S.Ready(S.Context)==STATUS_NOT_SUPPORTED);}
 F->Rate=48000;F->Channels=3;C(S.Access(S.Context)==STATUS_NOT_SUPPORTED);
 for(ULONG Ch: {1u,2u}){F->Channels=Ch;C(S.Access(S.Context)==0&&S.Prepare(S.Context)==0);}
 C(!SpeakerEnables&&!AmpUps);
 // RUN: I2S3 clocks under the IRQ executor first, then amplifiers. The first
 // playback of the boot stays marked until it stops cleanly.
 auto Marks=SpeakerMarks;
 C(S.Ready(S.Context)==0&&SpeakerEnables==1&&AmpUps==1&&Executes==1);
 C(SpeakerMarks==Marks+1&&AttemptMarker==(0x100u|MtkAudioStageSpeaker));
 C(S.Ready(S.Context)==0&&SpeakerEnables==1&&AmpUps==1);          // already running
 C(S.Prepare(S.Context)==STATUS_DEVICE_NOT_READY);
 // PAUSE after stock DL1 STOP: amplifiers down, then clocks off.
 C(S.Stopped(S.Context)==0&&AmpDowns==1&&SpeakerDisables==1&&S.Stopped(S.Context)==0&&AmpDowns==1);
 C(!AttemptMarker); // later playbacks are not marked
 // Amplifier power-up failure stops the clocks again; nothing left on.
 AmpUpStatus=STATUS_DEVICE_NOT_READY;
 C(S.Ready(S.Context)==STATUS_DEVICE_NOT_READY&&SpeakerEnables==2&&SpeakerDisables==2&&LastStage==MtkAudioStageAmpPower);
 AmpUpStatus=0;C(S.Prepare(S.Context)==0);
 // AFE path failure: disabled again, amplifiers never powered.
 SpeakerFail=true;C(S.Ready(S.Context)==STATUS_DEVICE_DATA_ERROR&&SpeakerDisables==3&&AmpUps==2&&LastStage==MtkAudioStageSpeaker);SpeakerFail=false;
 // Faulted/removed IRQ executor refuses all AFE access.
 ExecuteStatus=STATUS_DEVICE_NOT_READY;C(S.Ready(S.Context)==STATUS_DEVICE_NOT_READY&&AmpUps==2);ExecuteStatus=0;
 // Pause reports an amplifier I2C failure; stream close ignores it once clocks stop.
 C(S.Ready(S.Context)==0);AmpDownStatus=STATUS_IO_TIMEOUT;
 C(S.Stopped(S.Context)==STATUS_IO_TIMEOUT&&S.Prepare(S.Context)==0);
 C(S.Ready(S.Context)==0&&S.Remove(S.Context)==0&&S.Prepare(S.Context)==0);AmpDownStatus=0;
 C(S.Remove(S.Context)==0);
 // A clock-stop failure keeps the stream path marked on.
 C(S.Ready(S.Context)==0);ExecuteStatus=STATUS_DEVICE_NOT_READY;
 C(S.Stopped(S.Context)==STATUS_DEVICE_NOT_READY&&S.Prepare(S.Context)==STATUS_DEVICE_NOT_READY);
 // It is recorded once per status, not on every retried stop.
 C(LastStage==MtkAudioStageSpeaker&&LastRecord==STATUS_DEVICE_NOT_READY&&LastLocation==MTK_AUDIO_SPEAKER_STOP);
 {auto N=Records;C(S.Stopped(S.Context)==STATUS_DEVICE_NOT_READY&&Records==N);}
 ExecuteStatus=0;
 C(S.Remove(S.Context)==0&&S.Prepare(S.Context)==0);

 // This is the render lifecycle's actual route selection. The provider and
 // codec transport are mocked here; CapturePmicTest runs the real codec.
 const auto AmpStarts=AmpUps;
 const auto HpStarts=HeadphoneStarts.load(),HpOns=HeadphoneOns.load(),HpOffs=HeadphoneOffs.load();
 JackFlags=MTK_AUDIO_JACK_OUTPUT;
 C(S.Ready(S.Context)==0&&AmpUps==AmpStarts&&HeadphoneObject.Enabled);
 C(HeadphoneStarts==HpStarts+1&&HeadphoneOns==HpOns+1&&(AfeRegs[0x124/4]&1));
 C(S.Stopped(S.Context)==0&&HeadphoneOffs==HpOffs+1&&!HeadphoneObject.Open&&!(AfeRegs[0x124/4]&1));
 HeadphoneStartStatus=STATUS_IO_TIMEOUT;
 C(S.Ready(S.Context)==STATUS_IO_TIMEOUT&&!HeadphoneObject.Open&&AmpUps==AmpStarts);
 C(HeadphoneOffs==HpOffs+2&&!(AfeRegs[0x124/4]&1)&&S.Prepare(S.Context)==0);
 HeadphoneStartStatus=STATUS_SUCCESS;JackFlags=0;JackEpoch++;
 C(K.PowerOff(K.Context,&M)==0&&AfeOffs==1);
 O->Powered=false;O->Lease=false;F->Rate=F->Channels=0;
 // An AFE power-on failure is recorded as the start stage.
 AfeOnFail=true;C(K.PowerOn(K.Context,&M)==STATUS_DEVICE_DATA_ERROR&&LastStage==MtkAudioStageAfePower);AfeOnFail=false;
 // A path-reset failure stops the start before the AFE power-on.
 {auto Ons=AfeOns,Resets=AfeResets;AfeResetFail=true;LastStage=0;
  C(K.PowerOn(K.Context,&M)==STATUS_DEVICE_DATA_ERROR&&LastStage==MtkAudioStageAfePower&&AfeOns==Ons&&AfeResets==Resets+1);
  AfeResetFail=false;}
 C(SpeakerMarks==Marks+1);
}
// The first playback of a start whose clock stop fails: the stop returned, so
// its marker ends (unproven) and the failure is recorded; the next playback
// is marked again until one stops cleanly.
static bool ExerciseStopFailure;
static void ExerciseFirstStopFailure(MTK_WAVECYCLIC_BOARD *O,const MTK_WAVECYCLIC_BOARD_CONTRACT &K){
 MTK_AFE_MAPPED_IO M={};C(K.PowerOn(K.Context,&M)==0);
 auto F=LastFactory;auto &S=F->Contract;
 O->Powered=true;O->Lease=true;F->Rate=48000;F->Channels=2;
 auto Marks=SpeakerMarks;
 C(S.Access(S.Context)==0&&S.Prepare(S.Context)==0&&S.Ready(S.Context)==0);
 C(SpeakerMarks==Marks+1&&AttemptMarker==(0x100u|MtkAudioStageSpeaker));
 ExecuteStatus=STATUS_DEVICE_NOT_READY;auto N=Records;
 C(S.Stopped(S.Context)==STATUS_DEVICE_NOT_READY&&!AttemptMarker&&Records==N+1);
 C(LastStage==MtkAudioStageSpeaker&&LastLocation==MTK_AUDIO_SPEAKER_STOP&&LastRecord==STATUS_DEVICE_NOT_READY);
 ExecuteStatus=0;C(S.Stopped(S.Context)==0&&!AttemptMarker&&Records==N+1);
 C(S.Ready(S.Context)==0&&SpeakerMarks==Marks+2&&AttemptMarker==(0x100u|MtkAudioStageSpeaker));
 C(S.Stopped(S.Context)==0&&!AttemptMarker);
 C(S.Ready(S.Context)==0&&SpeakerMarks==Marks+2&&!AttemptMarker); // proven: not marked again
 C(S.Remove(S.Context)==0&&K.PowerOff(K.Context,&M)==0);
 O->Powered=false;O->Lease=false;F->Rate=F->Channels=0;
}
NTSTATUS MtkWaveCyclicBoardOpen(MTK_WAVECYCLIC_BOARD *O,PDEVICE_OBJECT D,PDEVICE_OBJECT P,
 PIRP,PUNKNOWN Parent,PUNKNOWN,PRESOURCELIST R,const MTK_WAVECYCLIC_MINIPORT_PROVIDER &Provider,
 const MTK_WAVECYCLIC_BOARD_CONTRACT &K){
 LastBoard=O;BoardCalls++;LastProvider=Provider;C(D==ExpectedDevice&&P==AssociatedPdo&&K.AccessReady);
 auto M=R->FindTranslatedEntry(CmResourceTypeMemory,0);
 if(M->u.Memory.Start.QuadPart!=0x11210000)return STATUS_DEVICE_DATA_ERROR;
 O->Contract=K;Parent->AddRef();O->Parent=Parent;R->AddRef();O->Resources=R;
 NTSTATUS S=K.ClaimDomain(K.Context);if(S==0){O->DomainHeld=true;C(PdoRefs==2);S=K.AccessReady(K.Context);}
 C(S==AmplifierStartStatus);
 if(S==0&&ExerciseRuntime)ExerciseContracts(O,K);
 if(S==0&&ExerciseStopFailure)ExerciseFirstStopFailure(O,K);
 if(S==0&&PowerInOpen)C(K.PowerOn(K.Context,&O->Mapping.Mapping)==0);
 if(KeepBoard){
  // A reference can drop while BoardOpen is publishing Started outside
  // StreamLock. Let the pre-created worker run before Start's first record.
  C(!LastFactory->Stream);
  auto W=Waiting.load();Parent->AddRef();Parent->Release();
  O->Started=S==STATUS_SUCCESS;
  if(EarlyThread){
   for(unsigned I=0;I<20000&&Waiting==W;I++)std::this_thread::sleep_for(std::chrono::microseconds(100));
   C(Waiting!=W);
  }
  return S;
 }
 if(PublishFixture){
  C(LastFactory->Contract.Publish(LastFactory->Contract.Context,&FixtureS,&PublicS)==0);
  LastFactory->Published=true;LastFactory->Closing=true;
  // Deliberately fake the post-STOP/pre-COM-close boundary; never physical I/O.
  O->Irq.Initialized=true;O->Irq.Closed=true;O->Port.PublicationClosed=true;
  return S;
 }
 C(K.DetachStreams(K.Context)==0);
 C(K.DrainService(K.Context)==STATUS_SUCCESS); // idempotent after export reclaim
 MtkWaveCyclicBoardClose(O);
 // A later board stage (IRQ/port) failing after full admission.
 return S==0&&(ExerciseRuntime||ExerciseStopFailure)?STATUS_DEVICE_NOT_READY:S;
}

static bool EndpointOpens;
NTSTATUS MtkAudioEndpointOpen(MTK_AUDIO_ENDPOINT *,PDEVICE_OBJECT,PIRP,PUNKNOWN,PRESOURCELIST,MTK_WAVECYCLIC_PORT_OWNER *){assert(EndpointOpens);return STATUS_SUCCESS;}
NTSTATUS MtkAudioEndpointOpenWithJack(MTK_AUDIO_ENDPOINT *E,PDEVICE_OBJECT D,PIRP I,
 PUNKNOWN P,PRESOURCELIST R,MTK_WAVECYCLIC_PORT_OWNER *W){
 C(JackMonitorOpen);return MtkAudioEndpointOpen(E,D,I,P,R,W);
}
NTSTATUS MtkAudioEndpointWithdraw(MTK_AUDIO_ENDPOINT *O){Withdraws++;C(!O->Port&&!O->Connected&&!O->Registered);O->Closing=true;return 0;}
NTSTATUS MtkAudioEndpointClose(MTK_AUDIO_ENDPOINT *O){C(!O->Port&&!O->Connected&&!O->Registered);return 0;}
#ifndef MTK_AUDIO_DUPLEX_TEST
NTSTATUS MtkAfeIrqRecoverySurpriseRemove(MTK_AFE_IRQ_RECOVERY *,NTSTATUS (*)(void *),void *){assert(false);return STATUS_DEVICE_NOT_READY;}
#endif
static PDRIVER_ADD_DEVICE InstalledAdd;static PDRIVER_UNLOAD InstalledUnload;
static PCPFNSTARTDEVICE InstalledStart;static unsigned Added,Unloaded;
extern "C" NTSTATUS MtkPortClsInitialize(MTK_PORTCLS_OWNER *O,PDRIVER_OBJECT D,PUNICODE_STRING,
 PDRIVER_ADD_DEVICE A,PDRIVER_UNLOAD U){O->Driver=D;InstalledAdd=A;InstalledUnload=U;return 0;}
extern "C" NTSTATUS MtkPortClsFinishUnload(MTK_PORTCLS_OWNER *O){C(O->Driver!=nullptr);O->Driver=nullptr;Unloaded++;return 0;}
static ULONG PortClsMaxObjects;
NTSTATUS PcAddAdapterDevice(PDRIVER_OBJECT D,PDEVICE_OBJECT P,PCPFNSTARTDEVICE S,ULONG N,ULONG Bytes){
 PortClsMaxObjects=N;
 C(D&&P&&S&&N==6+MTK_HFP_MAX_SUBDEVICES&&Bytes==PORT_CLASS_DEVICE_EXTENSION_SIZE+sizeof(MTK_AUDIO_CYCLIC_DEVICE));InstalledStart=S;Added++;return 0;
}
NTSTATUS PcDispatchIrp(PDEVICE_OBJECT D,PIRP I){
 Forwarded++;if(PoisonRemove&&I->Stack.MinorFunction==IRP_MN_REMOVE_DEVICE)D->DeviceExtension=nullptr;
 return DispatchStatus;
}
void IoCompleteRequest(PIRP I,char Boost){
 if(I->Stack.Parameters.DeviceIoControl.IoControlCode==IOCTL_MTK_SPEECH){
  C(Boost==IO_NO_INCREMENT&&!I->IoStatus.Information);Completed++;return;
 }
 C(Boost==IO_NO_INCREMENT&&I->IoStatus.Status==(Hfp.Busy?STATUS_DEVICE_BUSY:(NT_SUCCESS(CloseStatus)?STATUS_DEVICE_NOT_READY:CloseStatus))&&!I->IoStatus.Information);Completed++;}
#ifndef MTK_AUDIO_DUPLEX_TEST
int main(){
 DRIVER_OBJECT Driver={};UNICODE_STRING Registry={};Resources R;
 alignas(16) unsigned char Extension[PORT_CLASS_DEVICE_EXTENSION_SIZE+sizeof(MTK_AUDIO_CYCLIC_DEVICE)]={};
 _DEVICE_OBJECT Device={Extension},Pdo={nullptr};_IRP StartIrp={};
 ExpectedDevice=&Device;AssociatedPdo=&Pdo;
 C(DriverEntry(&Driver,&Registry)==0&&InstalledAdd&&InstalledUnload);
 C(InstalledAdd(&Driver,ExpectedDevice)==0&&Added==1&&InstalledStart);

 for(Fail=0;Fail<=1;Fail++){
  Allocations=Frees=Maps=Unmaps=0;
  NTSTATUS S=InstalledStart(ExpectedDevice,&StartIrp,&R);
  C(S==(Fail?STATUS_INSUFFICIENT_RESOURCES:STATUS_DEVICE_NOT_READY));
  C(!Fail||(LastStage==MtkAudioStageBoard&&LastLocation==MTK_AUDIO_BOARD_RUNTIME&&LastRecord==S));
  C(R.Refs==1&&!Maps&&!Unmaps&&!PdoRefs&&!Puts&&!DmaGetCalls);
  RunThreads();C(Frees==(Fail?0u:1u));
 }
 Fail=0;
 unsigned Reads=AmplifierReads,Opens=AmplifierOpens;
 R.ConnectionCount=1;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);
 RunThreads();C(AmplifierReads==Reads&&AmplifierOpens==Opens&&!FrameworkLive);
 R.ConnectionCount=2;
 R.RawConnections[1].u.Connection.IdHighPart++;
 AmplifierStartStatus=STATUS_DEVICE_DATA_ERROR;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==AmplifierStartStatus);
 RunThreads();C(AmplifierReads==Reads&&AmplifierOpens==Opens&&!FrameworkLive);
 R.RawConnections[1].u.Connection.IdHighPart--;
 R.Connections[1].u.Connection.Type=0xff;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_DATA_ERROR);
 RunThreads();C(AmplifierReads==Reads&&AmplifierOpens==Opens&&!FrameworkLive);
 R.Connections[1]=R.RawConnections[1];
 // Platform not ready: amplifiers are never touched.
 AmplifierStartStatus=STATUS_DEVICE_NOT_READY;auto Platforms=PlatformCalls;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);
 RunThreads();C(PlatformCalls==Platforms+1&&AmplifierReads==Reads&&LastStage==MtkAudioStagePlatform);
 PlatformStatus=0;
 BadAmplifier=2;AmplifierStartStatus=STATUS_NO_SUCH_DEVICE;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==AmplifierStartStatus);
 RunThreads();C(AmplifierReads==Reads+2&&AmplifierOpens==Opens&&!FrameworkLive&&LastStage==MtkAudioStageAmpIdentify);
 BadAmplifier=0;AmplifierStartStatus=STATUS_DEVICE_NOT_READY;PlatformStatus=STATUS_DEVICE_NOT_READY;
 FailThread=true;auto BeforeBoard=BoardCalls;auto BeforeThread=ThreadCreates;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_INSUFFICIENT_RESOURCES);
 C(BoardCalls==BeforeBoard&&ThreadCreates==BeforeThread+1&&!ThreadPins);FailThread=false;
 C(LastStage==MtkAudioStageBoard&&LastLocation==MTK_AUDIO_BOARD_RUNTIME&&LastRecord==STATUS_INSUFFICIENT_RESOURCES);
 FailFramework=true;BeforeBoard=BoardCalls;PlatformStatus=0;AmplifierStartStatus=STATUS_INSUFFICIENT_RESOURCES;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_INSUFFICIENT_RESOURCES);
 RunThreads();C(BoardCalls==BeforeBoard+1&&!FrameworkLive&&!ThreadPins&&!NotesHeld&&!PdoRefs&&LastStage==MtkAudioStageAmpOpen);FailFramework=false;
 // Full admission: amplifiers configured, AFE power hooks and stream contract
 // exercised, then a later board stage fails and everything is released.
 AmplifierStartStatus=0;ExerciseRuntime=true;Opens=AmplifierOpens;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);
 RunThreads();C(AmplifierOpens==Opens+1&&AmplifierCloses==AmplifierOpens&&!FrameworkLive&&!PdoRefs&&LastStage==MtkAudioStageAfePower);
 ExerciseRuntime=false;ExerciseStopFailure=true;Opens=AmplifierOpens;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);ExerciseStopFailure=false;
 RunThreads();C(AmplifierOpens==Opens+1&&AmplifierCloses==AmplifierOpens&&!FrameworkLive&&!PdoRefs&&!AttemptMarker);
 // Completed Start records whether the optional ACF profile was applied
 // (value 0) or absent, leaving the amplifiers held down (value 1).
 ExerciseRuntime=false;EndpointOpens=true;
 C(!AttemptMarker);
 for(bool Profiled: {true,false}){
  AmpProfiled=Profiled;LastValue=0xffffffffu;Opens=AmplifierOpens;auto Ends=AttemptEnds;
  auto Mics=CaptureOpens,MicCloses=CaptureCloses,Fms=FmOpens,FmClosed=FmCloses;
  // A refused microphone or FM endpoint leaves the speaker start and the
  // other endpoint untouched.
  CaptureOpenStatus=Profiled?0:STATUS_DEVICE_NOT_READY;FmOpenStatus=Profiled?STATUS_DEVICE_NOT_READY:0;
  C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_SUCCESS&&LastStage==MtkAudioStageStarted&&LastRecord==0);
  C(CaptureOpens==Mics+1&&CaptureLive==Profiled);
  C(FmOpens==Fms+1&&FmOpenedAfter==CaptureOpens&&FmLive==!Profiled);
  C(FirstMark==(0x100u|MtkAudioStageBoard)&&LastMark==MtkAudioStageEndpoint&&!AttemptMarker&&AttemptEnds==Ends+1);
  C(LastValue==(Profiled?MTK_AUDIO_AMP_PROFILE_APPLIED:MTK_AUDIO_AMP_PROFILE_ABSENT)&&FrameworkLive==1&&AmplifierOpens==Opens+1);
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS&&!DeviceState(ExpectedDevice)->Runtime);
  C(!CaptureLive&&CaptureCloses==MicCloses+(Profiled?1u:0u));
  C(!FmLive&&FmCloses==FmClosed+(Profiled?0u:1u));
  RunThreads();C(AmplifierCloses==AmplifierOpens&&!FrameworkLive&&!PdoRefs);
 }
 // The valid no-AMPS resource template must not publish a speaker.
 // Either capture pair is enough. If neither opened, fail and unwind.
 R.ConnectionCount=0;EndpointOpens=false;Opens=AmplifierOpens;
 for(unsigned Missing=0;Missing<4;++Missing){
  CaptureOpenStatus=(Missing&1)?STATUS_DEVICE_NOT_READY:STATUS_SUCCESS;
  FmOpenStatus=(Missing&2)?STATUS_DEVICE_NOT_READY:STATUS_SUCCESS;
  const NTSTATUS Status=InstalledStart(ExpectedDevice,&StartIrp,&R);
  C(AmplifierOpens==Opens && !FrameworkLive);
  if(Missing==3){
   C(Status==STATUS_DEVICE_NOT_READY && !DeviceState(ExpectedDevice)->Runtime);
  }else{
   C(Status==STATUS_SUCCESS && LastStage==MtkAudioStageStarted);
   C((LastValue&MTK_AUDIO_START_CAPTURE_ONLY) && CaptureLive==!(Missing&1) && FmLive==!(Missing&2));
   C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS);
  }
  RunThreads();C(!CaptureLive&&!FmLive&&!PdoRefs&&!AttemptMarker);
 }
 R.ConnectionCount=2;EndpointOpens=true;
 CaptureOpenStatus=0;FmOpenStatus=0;
 // A marker left by an interrupted attempt never refuses the start, however
 // many preceded it: the Interrupted record comes first and the Started
 // record still names the marker in its upper half. The next start is clean.
 {
  const struct {ULONG Result,Retry;} Found[]={{MtkAudioAttemptOtherBuild,0},{MtkAudioAttemptRetried,1},
   {MtkAudioAttemptRetried,2},{MtkAudioAttemptRetried,0xff},{MtkAudioAttemptClean,0}};
  for(auto &A:Found){
   const bool Marked=A.Result!=MtkAudioAttemptClean;const auto Begins=AttemptBegins;
   auto Ints=Interrupts;Opens=AmplifierOpens;
   AttemptMarker=Marked?0x100u|MtkAudioStageSpeaker:0;AttemptResult=A.Result;AttemptRetry=A.Retry;
   C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_SUCCESS&&AttemptBegins==Begins+1&&Interrupts==Ints+(Marked?1u:0u));
   if(Marked)C(InterruptStatus==STATUS_SUCCESS&&InterruptLocation==((A.Result<<8)|A.Retry)&&InterruptValue==(0x100u|MtkAudioStageSpeaker));
   C(LastStage==MtkAudioStageStarted&&LastRecord==0&&!AttemptMarker&&AmplifierOpens==Opens+1);
   C(LastValue==((Marked?0x108u<<16:0u)|(AmpProfiled?MTK_AUDIO_AMP_PROFILE_APPLIED:MTK_AUDIO_AMP_PROFILE_ABSENT)));
   C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS&&!DeviceState(ExpectedDevice)->Runtime);
   RunThreads();C(AmplifierCloses==AmplifierOpens&&!FrameworkLive&&!PdoRefs);
  }
  AttemptResult=MtkAudioAttemptOtherBuild;AttemptRetry=0;
 }
 // Adapter power: Start registers the runtime's IAdapterPowerManagement; a D0
 // after Dx re-verifies the platform read-only, gates AFE access and re-runs
 // the AFE power-on; the next PAUSE->RUN restores the amplifiers first.
 {
  Opens=AmplifierOpens;auto Registers=PowerRegisters;auto Unregisters=PowerUnregisters;
  C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_SUCCESS&&PowerRegisters==Registers+1&&PowerObject);
  C(LastStage==MtkAudioStageStarted&&!(LastValue&MTK_AUDIO_START_NO_POWER_RESTORE));
  auto Power=static_cast<IAdapterPowerManagement *>(PowerObject);
  auto B=LastBoard;auto F=LastFactory;auto &K=F->Contract;
  B->Started=B->Powered=B->Lease=B->Irq.Initialized=true;B->Mapping.Mapping.VirtualBase=(void *)(uintptr_t)0x1000;
  F->Rate=48000;F->Channels=2;ResumeVerify=true;
  POWER_STATE D0={},D3={};D0.DeviceState=PowerDeviceD0;D3.DeviceState=PowerDeviceD3;
  C(Power->QueryPowerChangeState(D3)==0&&Power->QueryDeviceCapabilities(nullptr)==0);
  // D0 while already D0 and lower states: no platform or AFE access.
  auto Platforms=PlatformCalls;auto Ons=AfeOns;auto Execs=Executes;
  Power->PowerChangeState(D0);C(PlatformCalls==Platforms&&AfeOns==Ons);
  auto Suspends=CaptureSuspends,FmSuspended=FmSuspends;auto Traces=PowerTraces;
  // Power-off and sealing are separate IRQ transactions on a powered board.
  const auto BeforeOff=AfeOffs;
  Power->PowerChangeState(D3);
  C(PlatformCalls==Platforms&&AfeOns==Ons&&AfeOffs==BeforeOff+1&&Executes==Execs+2&&CaptureSuspends==Suspends+1);
  C(FmSuspends==FmSuspended+1);
  C(PowerTraces==Traces+2&&PowerTraceStage==MtkAudioPowerTraceSeal&&PowerTraceLocation==1&&PowerTraceStatus==0);
  C(B->Mapping.Mapping.AccessClosed&&K.Access(K.Context)==STATUS_DEVICE_NOT_READY);
  C(K.Ready(K.Context)==STATUS_DEVICE_NOT_READY&&!AmpRestores&&AfeOns==Ons);
  Execs=Executes;
  Irql=DISPATCH_LEVEL;Power->PowerChangeState(D0);Irql=0;C(PlatformCalls==Platforms);
  // Domain lost (AudioPowerDxe failed on this boot): gate closed, no AFE
  // power-on, streams refused; the failure is recorded by the stream path.
  PlatformStatus=STATUS_DEVICE_NOT_READY;PlatformFailCode=MtkAudioPlatformDomainOff;Records=0;
  Power->PowerChangeState(D0);
  C(PlatformCalls==Platforms+1&&AfeOns==Ons&&Executes==Execs&&B->Mapping.Mapping.AccessClosed==1&&!Records);
  C(K.Access(K.Context)==STATUS_DEVICE_NOT_READY&&Records==1&&LastStage==MtkAudioStageResumePlatform);
  C(LastRecord==STATUS_DEVICE_NOT_READY&&LastValue==0);
  C(PowerTraceStage==MtkAudioPowerTraceResumePlatform&&PowerTraceStatus==STATUS_DEVICE_NOT_READY);
  C(K.Ready(K.Context)==STATUS_DEVICE_NOT_READY&&Records==1&&!AmpRestores&&Executes==Execs);
  // Only a playback prerequisite missing (pinmux): registers stay reachable,
  // streams are still refused, nothing is written.
  Power->PowerChangeState(D3);C(B->Mapping.Mapping.AccessClosed);
  PlatformFailCode=MtkAudioPlatformPinmux;
  Power->PowerChangeState(D0);C(!B->Mapping.Mapping.AccessClosed&&AfeOns==Ons&&K.Access(K.Context)==STATUS_DEVICE_NOT_READY);
  // Verified again: gate reopened, AFE power-on under the IRQ executor.
  Power->PowerChangeState(D3);C(B->Mapping.Mapping.AccessClosed);
  Execs=Executes;PlatformStatus=0;
  auto Resets=AfeResets;Power->PowerChangeState(D0);
  C(!B->Mapping.Mapping.AccessClosed&&AfeOns==Ons+1&&Executes==Execs+1&&K.Access(K.Context)==0&&AfeResets==Resets);
  C(PowerTraceStage==MtkAudioPowerTraceResumeReady&&PowerTraceStatus==0);
  // Next PAUSE->RUN: amplifier restore before the I2S3 clocks and power-up.
  auto Enables=SpeakerEnables;auto Ups=AmpUps;
  AmpRestoreStatus=STATUS_IO_TIMEOUT;
  C(K.Ready(K.Context)==STATUS_IO_TIMEOUT&&AmpRestores==1&&SpeakerEnables==Enables&&AmpUps==Ups&&LastStage==MtkAudioStageAmpProfile);
  AmpRestoreStatus=0;
  C(K.Ready(K.Context)==0&&AmpRestores==2&&SpeakerEnables==Enables+1&&AmpUps==Ups+1);
  C(K.Stopped(K.Context)==0&&K.Ready(K.Context)==0&&AmpRestores==2); // restored once
  C(K.Stopped(K.Context)==0);
  // AFE power-on failure after a passing check: streams refused, recorded.
  Power->PowerChangeState(D3);AfeOnFail=true;Records=0;
  Power->PowerChangeState(D0);AfeOnFail=false;
  C(!B->Mapping.Mapping.AccessClosed&&K.Access(K.Context)==STATUS_DEVICE_NOT_READY&&Records==1&&LastStage==MtkAudioStageResumeAfePower);
  Power->PowerChangeState(D3);ExecuteStatus=STATUS_DEVICE_NOT_READY;
  Power->PowerChangeState(D0);ExecuteStatus=0;C(K.Access(K.Context)==STATUS_DEVICE_NOT_READY);
  Power->PowerChangeState(D3);Power->PowerChangeState(D0);C(K.Access(K.Context)==0);
  // A stopped board (Started cleared) is never touched by a late callback.
  B->Started=false;Platforms=PlatformCalls;Power->PowerChangeState(D3);Power->PowerChangeState(D0);C(PlatformCalls==Platforms);
  C(PowerTraceStage==MtkAudioPowerTraceResumeSkipped&&PowerTraceLocation==1);
  B->Powered=B->Lease=B->Irq.Initialized=false;B->Mapping.Mapping.VirtualBase=nullptr;F->Rate=F->Channels=0;ResumeVerify=false;
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS&&PowerUnregisters==Unregisters+1&&!PowerObject);
  RunThreads();C(AmplifierCloses==AmplifierOpens&&!FrameworkLive&&!PdoRefs);
  // PortCls refusing the power interface does not fail a working Start.
  PowerRegisterStatus=STATUS_INSUFFICIENT_RESOURCES;
  C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_SUCCESS&&LastStage==MtkAudioStageStarted);
  C((LastValue&MTK_AUDIO_START_NO_POWER_RESTORE)&&!PowerObject);PowerRegisterStatus=0;
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS&&PowerUnregisters==Unregisters+1);
  RunThreads();C(!FrameworkLive&&!PdoRefs&&AmplifierOpens==Opens+2);
 }
 // MtkRenderDiag: one whole record at Start, after RUN, on the timer while
 // running (2 s steps for 20 s, then 30 s), at STOP, on a failed NewStream and
 // at Close, written by PASSIVE threads only (the fake checks every write).
 // The amplifier and AFE state found at Start precede any driver write.
 // Diagnostic read failures are reported in the record and change nothing.
 {
  std::memset(AfeRegs,0,sizeof AfeRegs);AfeRegs[0x040/4]=0x1001;AfeRegs[0x05c/4]=0x123480;
  AfeResetWrites=3;FoundReset=0x0230;PowerInOpen=true;EarlyThread=true;AmpProfiled=true;KeepBoard=true;
  JackMonitorAvailable=true;const auto MonitorCloses=JackMonitorCloses.load();
  {std::lock_guard<std::mutex> L(RenderLock);Renders.clear();}
  {std::lock_guard<std::mutex> L(FmDescribeLock);FmShadow=MTK_RENDER_DIAG_FM{};FmShadow.Flags=MTK_RENDER_DIAG_FM_PUBLISHED;
   FmShadow.MsSinceRun=MTK_RENDER_DIAG_NO_TIME;FmRunShadow=FmStoppedShadow=MTK_RENDER_DIAG_AFE{};}
  auto Settle=[]{std::this_thread::sleep_for(std::chrono::milliseconds(20));};
  auto Await=[](size_t N){
   for(unsigned I=0;I<20000&&RenderCount()<N;I++)std::this_thread::sleep_for(std::chrono::microseconds(500));
   C(RenderCount()==N);
  };
  auto Found=AfeDiagReads.load();
  C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_SUCCESS&&LastStage==MtkAudioStageStarted);
  C(AfeDiagReads==Found+MTK_RENDER_DIAG_AFE_REGISTERS);
  Await(1);auto D=RenderLast();
  auto JackChange=[](ULONG Flags,bool Present){
   JackFlags=Flags;++JackEpoch;
   const auto Signal=JackMonitorFixture.Signal;C(Signal);
   Signal(JackMonitorFixture.Context);
   for(unsigned I=0;I<10000&&CaptureJackPresent!=Present;++I)std::this_thread::sleep_for(std::chrono::microseconds(500));
   C(CaptureJackPresent==Present);
  };
  // Windows sees the headset microphone before any stream is opened.
  JackChange(MTK_AUDIO_JACK_OUTPUT|MTK_AUDIO_JACK_MIC,true);
  JackChange(0,false);
  C(D.Magic==MTK_RENDER_DIAG_MAGIC&&D.Version==2&&D.Version==MTK_RENDER_DIAG_VERSION&&D.Size==0x588&&D.Sequence==1&&D.Reason==MtkRenderDiagStart);
  // The start record precedes the FM open: an empty FM section.
  C(!D.Fm.Flags&&!D.Fm.OpenStatus&&D.Fm.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&!D.Fm.Runs&&!D.FmRun.Valid&&!D.FmLatest.Valid);
  C(D.AfeFound.Status==0&&D.AfeFound.Valid==0xffffffffu&&D.AfeFound.Value[7]==0x1001&&D.AfeFound.Ms==MTK_RENDER_DIAG_NO_TIME);
  C(D.AfeResetWrites==3&&D.AfeResetStatus==0&&D.AmpProfileState==MTK_AUDIO_AMP_PROFILE_APPLIED);
  const ULONG StartFlags=MTK_RENDER_DIAG_PROFILED|MTK_RENDER_DIAG_POWER_REGISTERED|MTK_RENDER_DIAG_AMP_RETAINED|MTK_RENDER_DIAG_I2S3_RETAINED;
  C(D.Flags==StartFlags&&D.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&D.MsSinceBoot==Clock/10000);
  C(D.Amp[0].ChipId==0x2113&&D.Amp[1].PowerUps==7&&D.AmpFound[1].Reset==0x0230&&D.AmpFound[0].Value[4]==0x4103);
  C(D.StartMsSinceBoot==Clock/10000&&D.StartsSinceLoad>1&&!D.ErrorWhere&&D.PlatformStatus==0);
  C(!D.AfeRun.Status&&!D.AfeRun.Valid&&!D.AmpRun[0].Valid&&!D.Runs); // not taken yet
  auto B=LastBoard;auto F=LastFactory;auto &K=F->Contract;
  C(K.Observe&&K.Created&&B->Started);
  B->Powered=B->Lease=B->Irq.Initialized=true;B->Mapping.Mapping.VirtualBase=(void *)(uintptr_t)0x1000;
  F->Rate=48000;F->Channels=2;F->FormatSize=104;ResumeVerify=true;
  // PAUSE->RUN: the AFE snapshot under the IRQ executor right after the
  // transition; the amplifier reads and the write are the worker thread's.
  auto Observes=AmpObserves.load();auto Ups=AmpUps;auto Execs=Executes;
  K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_PENDING);
  C(K.Ready(K.Context)==0&&AmpUps==Ups+1);
  Found=AfeDiagReads;K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_SUCCESS);
  C(AfeDiagReads==Found+MTK_RENDER_DIAG_AFE_REGISTERS);
  Await(2);D=RenderLast();
  C(Executes>=Execs+2&&AmpObserves==Observes+2);
  C(D.Sequence==2&&D.Reason==MtkRenderDiagRun&&D.Flags==(StartFlags|MTK_RENDER_DIAG_RUNNING|MTK_RENDER_DIAG_SPEAKER_ON));
  C(D.Fm.Flags==(MTK_RENDER_DIAG_FM_OPENED|MTK_RENDER_DIAG_FM_PUBLISHED)&&!D.Fm.OpenStatus&&!D.Fm.Irq14);
  C(D.Fm.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&!D.FmLatest.Valid&&FmDescribes>0);
  C(D.Runs==1&&D.SetState[KSSTATE_RUN]==1&&D.LastTransition==(KSSTATE_PAUSE|(KSSTATE_RUN<<8))&&D.LastTransitionStatus==0);
  C(D.AfeRun.Status==0&&D.AfeRun.Valid==0xffffffffu&&D.AfeRun.Ms==0&&D.AfeRun.Value[13]==0x123480&&!D.AfeRun.LaterUs);
  C(D.AmpRun[0].Status==0&&D.AmpRun[1].Valid==0xffff&&D.AmpRun[1].Value[5]==0x41&&D.AmpRun[0].Ms==0);
  C(D.MsSinceRun==0&&D.Rate==48000&&D.Channels==2&&D.FormatSize==104&&D.PlatformStatus==0);
  // Timer: nothing before it is due, then one write per due time.
  const uint64_t Run=Clock;auto At=[&](uint64_t Ms){Clock=Run+Ms*10000ull;};
  At(1999);Settle();C(RenderCount()==2);
  AfeRegs[0x05c/4]=0x1234c0;At(2000);Await(3);D=RenderLast();
  C(D.Reason==MtkRenderDiagTimer&&D.Sequence==3&&D.MsSinceRun==2000&&D.AfeLatest.Ms==2000&&D.AmpLatest[0].Ms==2000);
  C(D.AfeLatest.Status==0&&D.AfeLatest.Value[13]==0x1234c0&&D.AfeLatest.LaterCur==0x1234c0&&D.AfeLatest.LaterUs==15625); // the time that passed
  C(D.AmpLatest[1].Status==0&&D.AmpLatest[1].Valid==0xffff);
  auto PollWait=[](){const auto Timeout=LastTimeout.load();return Timeout<0&&Timeout>=-2500000LL;};
  for(unsigned I=0;I<20000&&!PollWait();I++)std::this_thread::sleep_for(std::chrono::microseconds(500));
  C(PollWait()); // hotplug polls every 250 ms; diagnostic writes are still 2 s apart
  At(3999);Settle();C(RenderCount()==3);
  At(4000);Await(4);C(RenderLast().MsSinceRun==4000);
  // A live route change keeps the existing render stream and DL1 positions.
  // Wait for the same worker that owns passive output polling on Windows.
  const auto Unmutes=HeadphoneUnmutes.load(),Closures=HeadphoneCloses.load();
  JackFlags=MTK_AUDIO_JACK_OUTPUT;JackEpoch++;At(4500);
  for(unsigned I=0;I<12000&&HeadphoneUnmutes==Unmutes;I++)std::this_thread::sleep_for(std::chrono::microseconds(500));
  C(HeadphoneUnmutes==Unmutes+1&&RenderCount()==4);
  JackFlags=0;JackEpoch++;At(4800);
  for(unsigned I=0;I<12000&&HeadphoneCloses==Closures;I++)std::this_thread::sleep_for(std::chrono::microseconds(500));
  C(HeadphoneCloses==Closures+1&&RenderCount()==4);
  At(25000);Await(5);D=RenderLast();C(D.Reason==MtkRenderDiagTimer&&D.MsSinceRun==25000);
  Settle();C(RenderCount()==5); // one write for the missed steps, next at 50 s
  At(49999);Settle();C(RenderCount()==5);
  // Diagnostic reads failing: recorded, no stream result changes.
  AfeReadStatus=STATUS_DEVICE_DATA_ERROR;AmpObserveStatus=STATUS_IO_TIMEOUT;
  At(50000);Await(6);D=RenderLast();
  C(D.Reason==MtkRenderDiagTimer&&D.MsSinceRun==50000&&D.AfeLatest.Status==(uint32_t)STATUS_DEVICE_DATA_ERROR&&!D.AfeLatest.Valid);
  C(!D.AfeLatest.LaterUs&&D.AmpLatest[0].Status==(uint32_t)STATUS_IO_TIMEOUT&&!D.AmpLatest[1].Valid&&!D.ErrorWhere);
  // RUN->PAUSE: synchronous snapshot before the stop sequence, then STOP write.
  Observes=AmpObserves;auto Downs=AmpDowns,Disables=SpeakerDisables;
  K.Observe(K.Context,KSSTATE_RUN,KSSTATE_PAUSE,STATUS_PENDING);
  C(AmpObserves==Observes+2);
  C(K.Stopped(K.Context)==0&&AmpDowns==Downs+1&&SpeakerDisables==Disables+1);
  K.Observe(K.Context,KSSTATE_RUN,KSSTATE_PAUSE,STATUS_SUCCESS);
  Await(7);D=RenderLast();
  C(D.Reason==MtkRenderDiagStop&&D.Flags==StartFlags&&D.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&D.SetState[KSSTATE_PAUSE]==1);
  C(D.LastTransition==(KSSTATE_RUN|(KSSTATE_PAUSE<<8))&&D.AmpLatest[0].Status==(uint32_t)STATUS_IO_TIMEOUT);
  C(D.AfeLatest.Status==(uint32_t)STATUS_DEVICE_DATA_ERROR&&D.AfeLatest.Ms==50000&&D.Runs==1);
  AfeReadStatus=0;AmpObserveStatus=0;
  At(80000);Settle();C(RenderCount()==7); // stopped: no timer
  // The next RUN works the same after the failed reads.
  K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_PENDING);C(K.Ready(K.Context)==0);
  K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_SUCCESS);
  Await(8);D=RenderLast();C(D.Reason==MtkRenderDiagRun&&D.Runs==2&&D.AfeRun.Status==0&&D.AmpRun[0].Status==0);
  K.Observe(K.Context,KSSTATE_RUN,KSSTATE_PAUSE,STATUS_PENDING);C(K.Stopped(K.Context)==0);
  K.Observe(K.Context,KSSTATE_RUN,KSSTATE_PAUSE,STATUS_SUCCESS);Await(9);
  // A failed transition is the last error, with both states.
  K.Observe(K.Context,KSSTATE_ACQUIRE,KSSTATE_STOP,STATUS_PENDING);
  K.Observe(K.Context,KSSTATE_ACQUIRE,KSSTATE_STOP,STATUS_DEVICE_DATA_ERROR);
  Await(10);D=RenderLast();
  C(D.Reason==MtkRenderDiagStop&&D.SetStateFailures==1&&D.SetState[KSSTATE_STOP]==1&&D.ErrorWhere==MTK_RENDER_DIAG_WHERE_SET_STATE);
  C(D.ErrorStatus==(uint32_t)STATUS_DEVICE_DATA_ERROR&&D.ErrorLocation==KSSTATE_ACQUIRE&&D.ErrorValue==KSSTATE_STOP);
  // Not PASSIVE: the observer does nothing at all.
  Found=AfeDiagReads;Irql=DISPATCH_LEVEL;
  K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_PENDING);K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_SUCCESS);
  Irql=PASSIVE_LEVEL;Settle();C(RenderCount()==10&&AfeDiagReads==Found);
  // NewStream: a failure is written, a success is not.
  K.Created(K.Context,STATUS_SUCCESS);Settle();C(RenderCount()==10);
  K.Created(K.Context,STATUS_INSUFFICIENT_RESOURCES);
  Await(11);D=RenderLast();
  C(D.Reason==MtkRenderDiagNewStream&&D.ErrorWhere==MTK_RENDER_DIAG_WHERE_NEW_STREAM&&D.ErrorStatus==(uint32_t)STATUS_INSUFFICIENT_RESOURCES);
  C(D.ErrorLocation==104&&D.SetState[KSSTATE_RUN]==2&&D.Sequence==11);
  {std::lock_guard<std::mutex> L(RenderLock);for(size_t I=0;I<Renders.size();I++)C(Renders[I].Sequence==I+1);}
  // The external audio domain can disappear without an adapter Dx callback.
  // Keep the stream result independent of refused diagnostic reads.
  K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_PENDING);C(K.Ready(K.Context)==0);
  PlatformFailCode=MtkAudioPlatformDomainOff;PlatformStatus=STATUS_DEVICE_NOT_READY;
  Found=AfeDiagReads;K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_SUCCESS);
  Await(12);D=RenderLast();
  C(AfeDiagReads==Found&&!D.AfeRun.Valid&&D.AfeRun.Status==(uint32_t)STATUS_DEVICE_NOT_READY);
  C(D.PlatformCode==MtkAudioPlatformDomainOff&&!D.LastTransitionStatus&&(D.Flags&MTK_RENDER_DIAG_RUNNING));
  Clock+=20000000;Await(13);D=RenderLast();
  C(D.Reason==MtkRenderDiagTimer&&AfeDiagReads==Found&&!D.AfeLatest.Valid&&!D.AfeLatest.LaterUs);
  C(D.AfeLatest.Status==(uint32_t)STATUS_DEVICE_NOT_READY&&D.PlatformCode==MtkAudioPlatformDomainOff);
  // A fresh snapshot succeeds, then power goes away during the wait to CUR.
  PlatformStatus=0;LoseDomainOnSleep=true;
  Clock+=20000000;Await(14);D=RenderLast();LoseDomainOnSleep=false;
  C(AfeDiagReads==Found+MTK_RENDER_DIAG_AFE_REGISTERS&&D.AfeLatest.Valid==0xffffffffu&&!D.AfeLatest.Status);
  C(!D.AfeLatest.LaterUs&&!D.AfeLatest.LaterCur&&D.PlatformCode==MtkAudioPlatformDomainOff);
  Found=AfeDiagReads;K.Observe(K.Context,KSSTATE_RUN,KSSTATE_PAUSE,STATUS_PENDING);
  C(AfeDiagReads==Found);PlatformStatus=0;C(K.Stopped(K.Context)==0);
  K.Observe(K.Context,KSSTATE_RUN,KSSTATE_PAUSE,STATUS_SUCCESS);Await(15);
  C(!RenderLast().AfeLatest.Valid&&RenderLast().AfeLatest.Status==(uint32_t)STATUS_DEVICE_NOT_READY);
  // FM: a change request from its owner writes reason 8 with the owner's
  // section and RUN snapshot; while it runs, its own timer (2 s from its RUN,
  // then the render schedule) reads the FM registers and VUL2_CUR once more
  // for reason 9; once stopped, latest is the owner's read before the stop.
  // The IRQ14 count and a refused notification are the ISR's.
  {
   C(FmChanged&&FmChangedContext);
   auto &H=B->Irq.Owner.Handler;
   MTK_RENDER_DIAG_AFE Mark={};Mark.Valid=0xffffffffu;Mark.Ms=0;
   for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++)Mark.Value[I]=0xf0000000u|I;
   {std::lock_guard<std::mutex> L(FmDescribeLock);
    FmShadow.Flags=MTK_RENDER_DIAG_FM_PUBLISHED|MTK_RENDER_DIAG_FM_RUNNING|MTK_RENDER_DIAG_FM_CLOCK_CLEARED;
    FmShadow.Runs=1;FmShadow.MsSinceRun=0;FmShadow.RingBytes=7680;FmShadow.PeriodBytes=1920;
    FmShadow.PositionCalls=4;FmShadow.LastPosition=960;FmRunShadow=Mark;}
   InterlockedExchange(&H.Fm,3);LastTimeout=0;
   FmChanged(FmChangedContext);Await(16);D=RenderLast();
   C(D.Reason==MtkRenderDiagFm&&D.Sequence==16&&D.Fm.Runs==1&&D.Fm.MsSinceRun==0&&D.Fm.Irq14==3&&!D.Fm.OpenStatus);
   C(D.Fm.Flags==(MTK_RENDER_DIAG_FM_OPENED|MTK_RENDER_DIAG_FM_PUBLISHED|MTK_RENDER_DIAG_FM_RUNNING|MTK_RENDER_DIAG_FM_CLOCK_CLEARED));
   C(D.Fm.RingBytes==7680&&D.Fm.PeriodBytes==1920&&D.Fm.PositionCalls==4&&D.Fm.LastPosition==960);
   C(!std::memcmp(&D.FmRun,&Mark,sizeof Mark)&&!D.FmLatest.Valid&&!D.FmLatest.Status); // no timer read yet
   for(unsigned I=0;I<20000&&LastTimeout!=-20000000LL;I++)std::this_thread::sleep_for(std::chrono::microseconds(500));
   C(LastTimeout==-20000000LL);
   auto FmAt=[](ULONG Ms){std::lock_guard<std::mutex> L(FmDescribeLock);FmShadow.MsSinceRun=Ms;};
   FmAt(1999);Settle();C(RenderCount()==16);
   AfeRegs[0x21c/4]=0x40000400;AfeRegs[0xc78/4]=0xa0d;auto Reads=AfeDiagReads.load();
   FmAt(2000);Await(17);D=RenderLast();
   C(D.Reason==MtkRenderDiagFmTimer&&D.Fm.MsSinceRun==2000&&D.FmLatest.Status==0&&D.FmLatest.Valid==0xffffffffu);
   C(D.FmLatest.Ms==2000&&D.FmLatest.Value[MTK_RENDER_DIAG_FM_CUR]==0x40000400&&D.FmLatest.Value[18]==0xa0d);
   C(D.FmLatest.LaterCur==0x40000400&&D.FmLatest.LaterUs==15625&&!std::memcmp(&D.FmRun,&Mark,sizeof Mark));
   C(AfeDiagReads==Reads+MTK_RENDER_DIAG_AFE_REGISTERS+1);
   FmAt(3999);Settle();C(RenderCount()==17);
   LoseDomainOnSleep=true;
   FmAt(25000);Await(18);D=RenderLast();LoseDomainOnSleep=false;PlatformStatus=0;
   C(D.Reason==MtkRenderDiagFmTimer&&D.FmLatest.Ms==25000&&D.FmLatest.Valid==0xffffffffu);
   C(!D.FmLatest.LaterUs&&!D.FmLatest.LaterCur&&D.PlatformCode==MtkAudioPlatformDomainOff);
   Settle();C(RenderCount()==18); // one write for the missed steps
   {std::lock_guard<std::mutex> L(FmDescribeLock);
    FmShadow.Flags=MTK_RENDER_DIAG_FM_PUBLISHED;FmShadow.MsSinceRun=MTK_RENDER_DIAG_NO_TIME;FmShadow.Stops=1;
    FmShadow.StopFailures=1;FmShadow.ErrorStage=0x38;FmShadow.ErrorStatus=(uint32_t)STATUS_IO_TIMEOUT;
    FmShadow.ErrorLocation=0x1b08;FmShadow.ErrorValue=0x80000;
    FmStoppedShadow=Mark;FmStoppedShadow.Ms=26000;FmStoppedShadow.Value[MTK_RENDER_DIAG_FM_CUR]=0x40000700;}
   InterlockedExchange(&H.FmFaulted,1);
   FmChanged(FmChangedContext);Await(19);D=RenderLast();
   C(D.Reason==MtkRenderDiagFm&&D.Fm.Flags==(MTK_RENDER_DIAG_FM_OPENED|MTK_RENDER_DIAG_FM_PUBLISHED|MTK_RENDER_DIAG_FM_REFUSED));
   C(D.Fm.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&D.Fm.Stops==1&&D.Fm.StopFailures==1&&D.Fm.ErrorStage==0x38);
   C(D.Fm.ErrorStatus==(uint32_t)STATUS_IO_TIMEOUT&&D.Fm.ErrorLocation==0x1b08&&D.Fm.ErrorValue==0x80000);
   C(D.FmLatest.Ms==26000&&D.FmLatest.Value[MTK_RENDER_DIAG_FM_CUR]==0x40000700&&!D.FmLatest.LaterUs);
   FmAt(80000);Settle();C(RenderCount()==19); // stopped: no FM timer
   InterlockedExchange(&H.FmFaulted,0);InterlockedExchange(&H.Fm,0);
  }
  // A refused monitor teardown retains the subscription and runtime.
  B->Powered=B->Lease=B->Irq.Initialized=false;B->Mapping.Mapping.VirtualBase=nullptr;F->Rate=F->Channels=0;
  JackMonitorStopStatus=STATUS_DEVICE_BUSY;
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_DEVICE_BUSY&&JackMonitorOpen);
  JackMonitorStopStatus=STATUS_SUCCESS;
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS);
  C(RenderCount()==20&&RenderLast().Reason==MtkRenderDiagClose&&!(RenderLast().Flags&MTK_RENDER_DIAG_RUNNING));
  RunThreads();C(!FrameworkLive&&!PdoRefs&&!ThreadPins&&!NotesHeld&&RenderCount()==20);
  C(!JackMonitorOpen&&!JackMonitorFixture.Signal&&JackMonitorCloses==MonitorCloses+1);
  JackMonitorAvailable=false;
  // Failing AFE reads at Start: the Start itself is unchanged.
  {std::lock_guard<std::mutex> L(RenderLock);Renders.clear();}
  AfeReadStatus=STATUS_DEVICE_DATA_ERROR;AfeResetWrites=0;FoundReset=0;FmOpenStatus=STATUS_DEVICE_NOT_READY;
  auto Describes=FmDescribes.load();
  C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_SUCCESS&&LastStage==MtkAudioStageStarted&&LastRecord==0);
  Await(1);D=RenderLast();
  C(D.Reason==MtkRenderDiagStart&&D.AfeFound.Status==(uint32_t)STATUS_DEVICE_DATA_ERROR&&!D.AfeFound.Valid);
  C(D.Flags==(MTK_RENDER_DIAG_PROFILED|MTK_RENDER_DIAG_POWER_REGISTERED)&&D.AfeResetWrites==0);
  AfeReadStatus=0;
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS&&RenderCount()==2);
  // A refused FM open: only its status, never a description.
  D=RenderLast();
  C(D.Fm.Flags==MTK_RENDER_DIAG_FM_OPENED&&D.Fm.OpenStatus==(uint32_t)STATUS_DEVICE_NOT_READY&&FmDescribes==Describes);
  C(D.Fm.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&!D.FmRun.Valid&&!D.FmLatest.Valid);FmOpenStatus=0;
  RunThreads();C(!FrameworkLive&&!PdoRefs&&!ThreadPins);
  PowerInOpen=false;EarlyThread=false;ResumeVerify=false;AfeResetWrites=0;KeepBoard=false;
 }
 // Stream release: once PortCls has released the exported stream (it closed
 // the pin), the worker thread reclaims it under the runtime's StreamLock and
 // writes a Release record. NewStream, through the runtime's provider,
 // reclaims first itself and refuses while the previous pin still holds its
 // stream. Counters and records follow every cycle.
 {
  std::memset(AfeRegs,0,sizeof AfeRegs);PowerInOpen=true;EarlyThread=true;AmpProfiled=true;ResumeVerify=true;KeepBoard=true;
  {std::lock_guard<std::mutex> L(RenderLock);Renders.clear();}
  auto Settle=[]{std::this_thread::sleep_for(std::chrono::milliseconds(20));};
  auto Await=[](size_t N){
   for(unsigned I=0;I<20000&&RenderCount()<N;I++)std::this_thread::sleep_for(std::chrono::microseconds(500));
   C(RenderCount()==N);
  };
  C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_SUCCESS);Await(1);size_t N=1;
  auto B=LastBoard;auto F=LastFactory;auto &K=F->Contract;const auto P=LastProvider;
  // The runtime's own provider wraps the factory's.
  C(P.Context!=(void *)F&&P.Initialize&&P.Create&&P.Initialize(P.Context,nullptr,nullptr,nullptr)==STATUS_SUCCESS);
  C(B->Started);B->Powered=B->Lease=B->Irq.Initialized=true;B->Mapping.Mapping.VirtualBase=(void *)(uintptr_t)0x1000;
  static int16_t Ring[480];for(unsigned I=0;I<480;I++)Ring[I]=(int16_t)(I%3?0:1000+I);
  FakeInfo={48000,4,3840,960,480,120,0x123400,KSSTATE_RUN,Ring};
  struct Pin {PMINIPORTWAVECYCLICSTREAM S=nullptr;PDMACHANNEL D=nullptr;PSERVICEGROUP G=nullptr;};
  auto Open=[&](NTSTATUS Expected){
   Pin X;C(P.Create(P.Context,nullptr,nullptr,&X.S,&X.D,&X.G)==Expected);
   C(Expected==STATUS_SUCCESS?(X.S&&X.D&&X.G&&F->Published):(!X.S&&!X.D&&!X.G));return X;
  };
  auto Run=[&]{
   K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_PENDING);C(K.Ready(K.Context)==0);
   K.Observe(K.Context,KSSTATE_PAUSE,KSSTATE_RUN,STATUS_SUCCESS);Await(++N);C(RenderLast().Reason==MtkRenderDiagRun);
  };
  auto Step=[&](KSSTATE From,KSSTATE To,bool Record){
   K.Observe(K.Context,From,To,STATUS_PENDING);if(From==KSSTATE_RUN)C(K.Stopped(K.Context)==0);
   K.Observe(K.Context,From,To,STATUS_SUCCESS);if(Record){Await(++N);C(RenderLast().Reason==MtkRenderDiagStop);}
  };
  // PortCls' pin takes its sink out of the group and releases the stream when
  // it closes; its destructor releases the group and the channel later.
  auto Destroy=[](Pin &X){if(X.G)X.G->Release();if(X.D)X.D->Release();X={};};
  auto Close=[&](Pin &X){X.S->Release();Destroy(X);};
  unsigned Released=0;Pin Old;
  // Open, RUN, then the pin closes in STOP (after a normal stop), during RUN
  // (no stop at all), in PAUSE or in ACQUIRE. On odd cycles the next pin is
  // open before the closed one is destroyed.
  for(unsigned Cycle=0;Cycle<60;Cycle++){
   const unsigned Kind=Cycle%4;
   if(Cycle&1)Destroy(Old);
   auto Creates=F->Creates;auto X=Open(STATUS_SUCCESS);C(F->Creates==Creates+1&&!F->CreateFailures);
   Destroy(Old);C(RelS.Refs==2&&RelD.Refs==2&&RelG.Refs==2);
   RelSink Sink;C(X.D==&RelD&&X.G==&RelG&&X.G->AddMember(&Sink)==STATUS_SUCCESS&&RelG.Member.load()==&Sink);
   Run();
   KSSTATE At=KSSTATE_RUN;
   if(Kind==0){Step(KSSTATE_RUN,KSSTATE_PAUSE,true);Step(KSSTATE_PAUSE,KSSTATE_ACQUIRE,false);Step(KSSTATE_ACQUIRE,KSSTATE_STOP,true);At=KSSTATE_STOP;}
   if(Kind==2){Step(KSSTATE_RUN,KSSTATE_PAUSE,true);At=KSSTATE_PAUSE;}
   if(Kind==3){Step(KSSTATE_RUN,KSSTATE_PAUSE,true);Step(KSSTATE_PAUSE,KSSTATE_ACQUIRE,false);At=KSSTATE_ACQUIRE;}
   ReclaimAt=At;
   auto Reclaimed=Reclaims.load();auto Observes=AmpObserves.load();auto Downs=AmpDowns;
   X.G->RemoveMember(&Sink);Settle();
   C(Reclaims==Reclaimed&&F->Published&&RenderCount()==N); // the pin still holds its stream
   X.S->Release(); // wakes the reclaim thread
   Await(++N);auto D=RenderLast();
   C(D.Reason==MtkRenderDiagRelease&&D.StreamReleases==++Released&&(D.ReleaseState&0xffu)==(uint32_t)At&&!(D.ReleaseState>>8));
   C(!(D.Flags&(MTK_RENDER_DIAG_RUNNING|MTK_RENDER_DIAG_SPEAKER_ON))&&D.MsSinceRun==MTK_RENDER_DIAG_NO_TIME&&D.State==(uint32_t)At);
   C(D.StreamCreates==(uint32_t)Creates+1&&!D.StreamCreateFailures&&!D.ErrorWhere);
   C(Reclaims==Reclaimed+1&&!F->Published&&!F->Stream&&!RelG.Member.load()&&Sink.Refs==1);
   C(RelS.Refs==1&&RelD.Refs==2&&RelG.Refs==2);Old=X;
   if(Kind==1){
    // Left running: one last look while the ring still existed, then the
    // speaker path is switched off by the stream's close.
    C(AmpObserves==Observes+2&&AmpDowns==Downs+1&&D.AfeLatest.Status==0&&D.AmpLatest[1].Valid==0xffff);
    C(D.Buffer.Bytes==960&&D.Buffer.Peak==1477&&D.Buffer.NonZero==160);
   }else C(AmpObserves==Observes&&AmpDowns==Downs);
  }
  Destroy(Old);C(RelD.Refs==1&&RelG.Refs==1);
  // A second pin while the first still holds its stream is refused (and
  // written); once the first is released, the next open succeeds.
  auto First=Open(STATUS_SUCCESS);Run();
  Open(STATUS_DEVICE_NOT_READY);Await(++N);auto D=RenderLast();
  C(D.Reason==MtkRenderDiagNewStream&&D.StreamCreateFailures==1&&D.ErrorWhere==MTK_RENDER_DIAG_WHERE_NEW_STREAM&&F->Published);
  // Final release of a running pin observes the same diagnostic guard.
  auto ReadsBeforeRelease=AfeDiagReads.load();PlatformStatus=STATUS_DEVICE_NOT_READY;
  ReclaimAt=KSSTATE_RUN;Close(First);
  Await(++N);C(RenderLast().Reason==MtkRenderDiagRelease&&RenderLast().StreamReleases==++Released);
  C(AfeDiagReads==ReadsBeforeRelease&&RenderLast().AfeLatest.Status==(uint32_t)STATUS_DEVICE_NOT_READY);
  PlatformStatus=0;
  auto Second=Open(STATUS_SUCCESS);
  // NewStream that finds the previous pin closed but not yet reclaimed does
  // it itself; the worker, woken by the same releases, waits for StreamLock.
  HoldCreate=true;Pin Third;
  std::thread Opener([&]{C(P.Create(P.Context,nullptr,nullptr,&Third.S,&Third.D,&Third.G)==STATUS_SUCCESS);});
  while(!InCreate.load())std::this_thread::yield();
  auto Before=Reclaims.load();ReclaimAt=KSSTATE_STOP;
  Close(Second);Settle();
  C(Reclaims==Before&&F->Published);
  HoldCreate=false;Opener.join();
  Await(++N);D=RenderLast();
  C(D.Reason==MtkRenderDiagRelease&&D.StreamReleases==++Released&&Reclaims==Before+1&&F->Published&&Third.S);
  Settle();C(Reclaims==Before+1&&RenderCount()==N);
  // A failed stop keeps the stream and is retried by the worker thread,
  // written once; NewStream meanwhile is refused. Success is written again.
  Run();ReclaimAt=KSSTATE_RUN;ReclaimStatus=STATUS_DEVICE_DATA_ERROR;Before=Reclaims;
  Close(Third);
  Await(++N);D=RenderLast();
  C(D.Reason==MtkRenderDiagRelease&&D.StreamReleases==Released&&(D.ReleaseState>>8)==1&&(D.ReleaseState&0xffu)==(uint32_t)KSSTATE_RUN);
  C(D.ErrorWhere==MTK_RENDER_DIAG_WHERE_RELEASE&&D.ErrorStatus==(uint32_t)STATUS_DEVICE_DATA_ERROR&&D.ErrorLocation==(uint32_t)KSSTATE_RUN);
  C(!(D.Flags&MTK_RENDER_DIAG_RUNNING));
  for(unsigned I=0;I<20000&&Reclaims<Before+5;I++)std::this_thread::sleep_for(std::chrono::microseconds(500));
  C(Reclaims>=Before+5&&RenderCount()==N&&F->Published&&LastTimeout==-100000LL); // 10 ms retries, no new record
  Open(STATUS_DEVICE_NOT_READY);Await(++N);C(RenderLast().Reason==MtkRenderDiagNewStream);
  ReclaimStatus=STATUS_SUCCESS;
  Await(++N);D=RenderLast();
  C(D.Reason==MtkRenderDiagRelease&&D.StreamReleases==++Released&&(D.ReleaseState>>8)>=5&&!F->Published);
  Before=Reclaims;Settle();C(Reclaims==Before&&RenderCount()==N);
  // A pin closed while the device is in Dx (AFE access sealed) is left for
  // the return to D0, which wakes the worker thread; no retry timer in Dx.
  C(PowerObject);auto Power=static_cast<IAdapterPowerManagement *>(PowerObject);
  POWER_STATE D0={},D3={};D0.DeviceState=PowerDeviceD0;D3.DeviceState=PowerDeviceD3;
  auto Last=Open(STATUS_SUCCESS);ReclaimAt=KSSTATE_STOP;Power->PowerChangeState(D3);C(B->Mapping.Mapping.AccessClosed);
  Before=Reclaims;Close(Last);Settle();
  C(Reclaims==Before&&F->Published&&RenderCount()==N);
  Power->PowerChangeState(D0);C(!B->Mapping.Mapping.AccessClosed);
  Await(++N);C(RenderLast().StreamReleases==++Released&&RenderLast().StreamCreates==66u&&RenderLast().StreamCreateFailures==2u);
  C(Reclaims==Before+1&&!F->Published);
  {std::lock_guard<std::mutex> L(RenderLock);for(size_t I=0;I<Renders.size();I++)C(Renders[I].Sequence==I+1);}
  B->Powered=B->Lease=B->Irq.Initialized=false;B->Mapping.Mapping.VirtualBase=nullptr;
  C(MtkAudioCyclicRelease(DeviceState(ExpectedDevice))==STATUS_SUCCESS&&RenderLast().Reason==MtkRenderDiagClose);
  RunThreads();C(!FrameworkLive&&!PdoRefs&&!ThreadPins);
  FakeInfo={};PowerInOpen=false;EarlyThread=false;ResumeVerify=false;KeepBoard=false;
 }
 EndpointOpens=false;AmpProfiled=true;
 ExerciseRuntime=false;AmplifierStartStatus=STATUS_DEVICE_NOT_READY;PlatformStatus=STATUS_DEVICE_NOT_READY;
 EarlyThread=true;
 for(unsigned I=0;I<25;I++){C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);RunThreads();C(!ThreadPins&&!PdoRefs);}
 EarlyThread=false;
 // A second Start reacquires the real software claim after failed admission.
 Fail=0;Allocations=Frees=0;C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);
 RunThreads();C(Allocations==1&&Frees==1&&!PdoRefs);
 Fail=0;
 for(unsigned Bad=0;Bad<13;Bad++){
  Resources BadResources;
  switch(Bad){
   case 0:BadResources.IrqCount=0;break;
   case 1:BadResources.IrqCount=2;break;
   case 2:BadResources.RawMissing=true;break;
   case 3:BadResources.TranslatedMissing=true;break;
   case 4:BadResources.RawIrq.Type=CmResourceTypeMemory;break;
   case 5:BadResources.Irq.Type=CmResourceTypeMemory;break;
   case 6:BadResources.RawIrq.Flags=1;break; // edge
   case 7:BadResources.Irq.Flags=1;break;
   case 8:BadResources.RawIrq.Flags=2;break; // MSI
   case 9:BadResources.Irq.Flags=2;break;
   case 10:BadResources.RawIrq.ShareDisposition=3;break;
   case 11:BadResources.Irq.ShareDisposition=3;break;
   case 12:BadResources.RawIrq.u.Interrupt.Vector=234;break; // unconverted SPI
  }
  unsigned Before=Allocations,BeforeMaps=Maps;
  C(InstalledStart(ExpectedDevice,&StartIrp,&BadResources)==STATUS_DEVICE_DATA_ERROR);
  C(Allocations==Before&&Maps==BeforeMaps&&BadResources.Refs==1&&!DmaGetCalls);
  // Recorded: the interrupt count found, or the raw vector (0 when absent).
  C(LastStage==MtkAudioStageResources&&LastRecord==STATUS_DEVICE_DATA_ERROR);
  if(Bad<2)C(LastLocation==MTK_AUDIO_RESOURCE_INTERRUPT&&LastValue==BadResources.IrqCount);
  else C(LastLocation==MTK_AUDIO_RESOURCE_INTERRUPT_SHAPE&&LastValue==(Bad==2||Bad==4?0u:Bad==12?234u:266u));
 }
 for(unsigned Count: {0u,2u}){
  R.Count=Count;unsigned Before=Allocations;
  C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_DATA_ERROR);
  C(Allocations==Before&&!DmaGetCalls);
  C(LastStage==MtkAudioStageResources&&LastLocation==MTK_AUDIO_RESOURCE_MEMORY&&LastValue==Count);
 }
 R.Count=1;R.D.u.Memory.Start.QuadPart++;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_DATA_ERROR);
 C(R.Refs==1&&Maps==Unmaps);
 C(InstalledStart(nullptr,&StartIrp,&R)==STATUS_INVALID_PARAMETER);
 RunThreads();
 // Retain initial Runtime ownership in the FDO across failed cleanup.
 R.D.u.Memory.Start.QuadPart=0x11210000;
 auto Slot=DeviceState(ExpectedDevice);auto Dispatch=Driver.MajorFunction[IRP_MJ_PNP];
 C(Slot&&Dispatch);CloseStatus=STATUS_DEVICE_NOT_READY;unsigned Before=Frees;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);
 C(Slot->Runtime&&Slot->CleanupStatus==CloseStatus&&Frees==Before&&PdoRefs==2);
 C(CleanupRecords&&CleanupOriginal!=STATUS_SUCCESS&&CleanupResult==CloseStatus);
 auto Retained=Slot->Runtime;unsigned BeforeAlloc=Allocations;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);
 C(Slot->Runtime==Retained&&Allocations==BeforeAlloc);
 C(LastStage==MtkAudioStageBoard&&LastLocation==MTK_AUDIO_BOARD_RETAINED&&LastRecord==STATUS_DEVICE_NOT_READY);
 // Queries of a simulated live board must not perform destructive cleanup.
 _IRP Q={};LastBoard->Started=true;auto C0=Closes,W0=Withdraws;
 for(auto Minor:{IRP_MN_QUERY_STOP_DEVICE,IRP_MN_QUERY_REMOVE_DEVICE}){
  Q.Stack.MinorFunction=Minor;C(Dispatch(ExpectedDevice,&Q)==STATUS_DEVICE_NOT_READY);
  C(Closes==C0&&Withdraws==W0&&LastBoard->Started&&Slot->Runtime==Retained&&!Slot->Removing);
 }
 Q.Stack.MinorFunction=IRP_MN_CANCEL_STOP_DEVICE;C(Dispatch(ExpectedDevice,&Q)==0&&LastBoard->Started);
 LastBoard->Started=false;Completed=Forwarded=0;
 Q.Stack.MinorFunction=IRP_MN_QUERY_REMOVE_DEVICE;
 C(Dispatch(ExpectedDevice,&Q)==STATUS_DEVICE_NOT_READY&&Completed==1&&!Forwarded&&Slot->Runtime==Retained);
 CloseStatus=0x103;C(Dispatch(ExpectedDevice,&Q)==STATUS_DEVICE_NOT_READY&&Completed==2&&!Forwarded&&Slot->Runtime==Retained);
 CloseStatus=0;C(Dispatch(ExpectedDevice,&Q)==0&&Forwarded==1&&!Slot->Runtime&&!PdoRefs);RunThreads();C(Frees==Before+1);
 Q.Stack.MinorFunction=IRP_MN_CANCEL_REMOVE_DEVICE;C(Dispatch(ExpectedDevice,&Q)==0&&Forwarded==2&&!Slot->Removing);
 // Failed START can be followed directly by final REMOVE, with no surprise IRP.
 CloseStatus=STATUS_DEVICE_NOT_READY;C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY);C(Slot->Runtime);
 // Leave generic Close failing: final removal releases only proven CPU-only state.
 Q.Stack.MinorFunction=IRP_MN_REMOVE_DEVICE;PoisonRemove=true;
 C(Dispatch(ExpectedDevice,&Q)==0&&Forwarded==3&&!Device.DeviceExtension&&!PdoRefs);
 Device.DeviceExtension=Extension;CloseStatus=0;C(!Slot->Runtime&&Slot->Removing);
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_INVALID_DEVICE_STATE);
 C(LastStage==MtkAudioStageBoard&&LastLocation==MTK_AUDIO_BOARD_REMOVING&&LastRecord==STATUS_INVALID_DEVICE_STATE);
 // A normal final REMOVE enters real runtime Release, unlike surprise.
 // The fake board edge models a completed normal STOP and releases its refs.
 *Slot={};CloseStatus=STATUS_DEVICE_NOT_READY;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY&&Slot->Runtime);
 LastBoard->Started=true;C0=Closes;CloseStatus=0;
 Slot->Hfp=&Hfp;Hfp={true,false,false};
 auto BeforeHfpForward=Forwarded;
 Q.Stack.MinorFunction=IRP_MN_QUERY_STOP_DEVICE;
 C(Dispatch(ExpectedDevice,&Q)==STATUS_DEVICE_BUSY&&Forwarded==BeforeHfpForward&&!Hfp.Stopped);
 Hfp.Busy=false;
 Q.Stack.MinorFunction=IRP_MN_STOP_DEVICE;
 C(Dispatch(ExpectedDevice,&Q)==0&&Hfp.Stopped&&!Hfp.Final&&Slot->Hfp==&Hfp&&!HfpReleases);
 Q.Stack.MinorFunction=IRP_MN_REMOVE_DEVICE;
 C(Dispatch(ExpectedDevice,&Q)==0&&!Device.DeviceExtension&&!Slot->Runtime&&!PdoRefs);
 C(Closes==C0+1&&!Slot->SurpriseRemoved&&HfpReleases==1&&!Slot->Hfp);
 Device.DeviceExtension=Extension;
 // Unexpected mapped state is never sent through normal MMIO close after
 // surprise. This is containment only; actual physical admission is sealed.
 *Slot={};CloseStatus=STATUS_DEVICE_NOT_READY;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY&&Slot->Runtime);
 LastBoard->Mapping.Mapping.VirtualBase=(void *)(uintptr_t)0x1000;
 C0=Closes;W0=Withdraws;Q.Stack.MinorFunction=IRP_MN_SURPRISE_REMOVAL;
 C(Dispatch(ExpectedDevice,&Q)==0&&Slot->Removing&&Slot->Runtime);
 C(Closes==C0&&Withdraws==W0&&Slot->CleanupStatus==STATUS_DEVICE_NOT_READY);
 // Remove the fake marker, not a device allocation; real DMA cannot be freed
 // by asserting this in production. Finish the actual CPU-only fixture.
 LastBoard->Mapping.Mapping.VirtualBase=nullptr;
 Q.Stack.MinorFunction=IRP_MN_REMOVE_DEVICE;C(Dispatch(ExpectedDevice,&Q)==0&&!Device.DeviceExtension&&!PdoRefs);
 Device.DeviceExtension=Extension;CloseStatus=0;
 // Separate never-started device: surprise/remove forwards without allocation.
 *Slot={};Q.Stack.MinorFunction=IRP_MN_SURPRISE_REMOVAL;C(Dispatch(ExpectedDevice,&Q)==0&&Slot->Removing);
 Q.Stack.MinorFunction=IRP_MN_REMOVE_DEVICE;C(Dispatch(ExpectedDevice,&Q)==0&&!Device.DeviceExtension);
 Device.DeviceExtension=Extension;
 Irql=2;C(InstalledAdd(&Driver,ExpectedDevice)==STATUS_INVALID_PARAMETER);Irql=0;
 RunThreads();
 // Live exported COM references survive final REMOVE and a pending PortCls
 // dispatch result. The extension disappears before heap-only retirement runs.
 *Slot={};Device.DeviceExtension=Extension;CloseStatus=STATUS_DEVICE_NOT_READY;PublishFixture=true;
 C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY&&Slot->Runtime&&PublicS);
 PublishFixture=false;auto OwnerRef=LastBoard->Parent;OwnerRef->AddRef(); // late sink-like Parent reference
 // A NewStream admitted before its stream is published must block STOP/withdraw.
 alignas(MtkWaveCyclicMiniport) unsigned char FakeMiniport[sizeof(MtkWaveCyclicMiniport)]={};
 LastBoard->Port.Miniport=reinterpret_cast<MtkWaveCyclicMiniport *>(FakeMiniport);
 auto BeforeQuiesce=MiniportQuiesces;auto BeforeStop=Closes;auto BeforeWithdraw=Withdraws;
 C(MtkAudioCyclicRelease(Slot)==STATUS_DEVICE_NOT_READY);
 C(MiniportQuiesces==BeforeQuiesce+1&&Closes==BeforeStop&&Withdraws==BeforeWithdraw&&Slot->Runtime);
 LastBoard->Port.Miniport=nullptr;
 DispatchStatus=0x103;Q.Stack.MinorFunction=IRP_MN_REMOVE_DEVICE;
 C(Dispatch(ExpectedDevice,&Q)==0x103&&!Device.DeviceExtension&&!Slot->Runtime);
 C(HostThreads.size()==1&&ThreadPins==1);
 auto Task=HostThreads.back();HostThreads.clear();std::atomic<bool> Exited{false};
 std::thread Retired([&]{Task->Routine(Task->Context);Exited=true;});
 C(!Exited);CpuCloseBlocked=true;auto CallsBefore=CpuCloseCalls.load();
 Irql=DISPATCH_LEVEL;PublicS->Release();Irql=0;
 while(CpuCloseCalls==CallsBefore)std::this_thread::yield();
 // NOT_READY must sleep, rather than quarantine or self-signal a retry loop.
 OwnerRef->AddRef();OwnerRef->Release();
 auto Event=HostEvents.back();unsigned StableCalls=0;
 for(;;){
  {std::lock_guard<std::mutex> L(Event->Lock);
   if(Event->Waiting&&!Event->Set){StableCalls=CpuCloseCalls.load();break;}}
  std::this_thread::yield();
 }
 for(unsigned I=0;I<10000;I++)std::this_thread::yield();
 C(CpuCloseCalls==StableCalls&&!Exited);
 CpuCloseBlocked=false;
 // Export refs may have drained, but Parent refs still protect the Runtime.
 C(!Exited);Irql=DISPATCH_LEVEL;OwnerRef->Release();Irql=0;
 Retired.join();C(Exited&&!PdoRefs&&R.Refs==1&&FixtureS.Refs==1);
 ThreadPins--;delete Task;DispatchStatus=0;CloseStatus=0;Device.DeviceExtension=Extension;
 // Quarantine deliberately retains lifetime indefinitely. Isolate its fixture
 // in a child so the parent test never pretends to release unproved hardware.
 {
  pid_t Child=fork();C(Child>=0);
  if(!Child){
   *Slot={};CloseStatus=STATUS_DEVICE_NOT_READY;
   C(InstalledStart(ExpectedDevice,&StartIrp,&R)==STATUS_DEVICE_NOT_READY&&Slot->Runtime);
   LastBoard->Mapping.Mapping.VirtualBase=(void*)(uintptr_t)0x1000;
   auto BeforeClose=Closes;Q.Stack.MinorFunction=IRP_MN_SURPRISE_REMOVAL;
   C(Dispatch(ExpectedDevice,&Q)==0&&Slot->Runtime&&Closes==BeforeClose);
   Q.Stack.MinorFunction=IRP_MN_REMOVE_DEVICE;
   C(Dispatch(ExpectedDevice,&Q)==0&&!Device.DeviceExtension&&!Slot->Runtime);
   C(ThreadPins==1&&HostThreads.size()==1&&PdoRefs==2&&Closes==BeforeClose);
   _exit(0); // no fictional rundown of the intentionally quarantined object
  }
  int Status=0;C(waitpid(Child,&Status,0)==Child&&WIFEXITED(Status)&&WEXITSTATUS(Status)==0);
 }
 RunThreads();C(!ThreadPins&&!NotesHeld&&NotesTaken); // every start and every ended worker gave its notes back
 for(auto E:HostEvents)delete E;for(auto L:HostLocks)delete L;for(auto M:HostMutexes)delete M;
 C(FrameworkCreates>0&&FrameworkCreates==FrameworkDeletes&&!FrameworkLive);
 InstalledUnload(&Driver);C(Unloaded==1&&!DriverOwner.Driver);
 printf("Audio DriverEntry/start: %u checks; real cyclic/domain/export owner, platform/amplifier/AFE contract, fake board edge\n",Checks.load());
}
#endif
